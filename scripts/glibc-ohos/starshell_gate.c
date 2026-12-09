/* StarShell Glibc Single-Gate: unified syscall virtualization for aarch64.
 *
 * Included by glibc's sysdeps/unix/sysv/linux/aarch64/sysdep.c so every
 * INTERNAL_SYSCALL_RAW / syscall() / DO_CALL / cancellable path-syscall in
 * ld.so, libc.so.6, libnss_files, libresolv, etc. flows through one gate.
 *
 * Rules inside this file:
 * - Never call malloc/free/getenv/snprintf/dlsym or touch errno.
 * - Return raw Linux syscall results (>= 0 on success, -errno on failure).
 * - Use RAW_SVC0..RAW_SVC6 for kernel syscalls so the gate never recurses.
 */

#include <asm/unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <sys/stat.h>

#ifndef AT_FDCWD
#define AT_FDCWD -100
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100
#endif
#ifndef AT_REMOVEDIR
#define AT_REMOVEDIR 0x200
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif
#ifndef AT_SYMLINK_FOLLOW
#define AT_SYMLINK_FOLLOW 0x400
#endif
#ifndef IN_DONT_FOLLOW
#define IN_DONT_FOLLOW 0x02000000
#endif
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif
#ifndef DT_LNK
#define DT_LNK 10
#endif
#ifndef O_PATH
#define O_PATH 010000000
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0100000
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 02000000
#endif
#ifndef PROT_READ
#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4
#endif
#ifndef MAP_PRIVATE
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED ((void *)-1)
#endif

#ifndef __NR_getcwd
#define __NR_getcwd 17
#endif
#ifndef __NR_inotify_add_watch
#define __NR_inotify_add_watch 27
#endif
#ifndef __NR_ioctl
#define __NR_ioctl 29
#endif
#ifndef __NR_mknodat
#define __NR_mknodat 33
#endif
#ifndef __NR_mkdirat
#define __NR_mkdirat 34
#endif
#ifndef __NR_unlinkat
#define __NR_unlinkat 35
#endif
#ifndef __NR_symlinkat
#define __NR_symlinkat 36
#endif
#ifndef __NR_linkat
#define __NR_linkat 37
#endif
#ifndef __NR_renameat
#define __NR_renameat 38
#endif
#ifndef __NR_statfs
#define __NR_statfs 43
#endif
#ifndef __NR_truncate
#define __NR_truncate 45
#endif
#ifndef __NR_faccessat
#define __NR_faccessat 48
#endif
#ifndef __NR_chdir
#define __NR_chdir 49
#endif
#ifndef __NR_fchmod
#define __NR_fchmod 52
#endif
#ifndef __NR_fchmodat
#define __NR_fchmodat 53
#endif
#ifndef __NR_fchownat
#define __NR_fchownat 54
#endif
#ifndef __NR_fchown
#define __NR_fchown 55
#endif
#ifndef __NR_openat
#define __NR_openat 56
#endif
#ifndef __NR_close
#define __NR_close 57
#endif
#ifndef __NR_getdents64
#define __NR_getdents64 61
#endif

#ifndef __NR_close_range
#define __NR_close_range 436
#endif
#ifndef __NR_fcntl
#define __NR_fcntl 25
#endif
#ifndef CLOSE_RANGE_UNSHARE
#define CLOSE_RANGE_UNSHARE (1U << 1)
#endif
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif
#ifndef FD_CLOEXEC
#define FD_CLOEXEC 1
#endif
#ifndef __NR_pread64
#define __NR_pread64 67
#endif
#ifndef __NR_readlinkat
#define __NR_readlinkat 78
#endif
#ifndef __NR_newfstatat
#define __NR_newfstatat 79
#endif
#ifndef __NR_fstat
#define __NR_fstat 80
#endif
#ifndef __NR_utimensat
#define __NR_utimensat 88
#endif
#ifndef __NR_setregid
#define __NR_setregid 143
#endif
#ifndef __NR_setgid
#define __NR_setgid 144
#endif
#ifndef __NR_setreuid
#define __NR_setreuid 145
#endif
#ifndef __NR_setuid
#define __NR_setuid 146
#endif
#ifndef __NR_setresuid
#define __NR_setresuid 147
#endif
#ifndef __NR_getresuid
#define __NR_getresuid 148
#endif
#ifndef __NR_setresgid
#define __NR_setresgid 149
#endif
#ifndef __NR_getresgid
#define __NR_getresgid 150
#endif
#ifndef __NR_setfsuid
#define __NR_setfsuid 151
#endif
#ifndef __NR_setfsgid
#define __NR_setfsgid 152
#endif
#ifndef __NR_getgroups
#define __NR_getgroups 158
#endif
#ifndef __NR_setgroups
#define __NR_setgroups 159
#endif
#ifndef __NR_prctl
#define __NR_prctl 167
#endif
#ifndef __NR_getpid
#define __NR_getpid 172
#endif
#ifndef __NR_getuid
#define __NR_getuid 174
#endif
#ifndef __NR_geteuid
#define __NR_geteuid 175
#endif
#ifndef __NR_getgid
#define __NR_getgid 176
#endif
#ifndef __NR_getegid
#define __NR_getegid 177
#endif
#ifndef __NR_bind
#define __NR_bind 200
#endif
#ifndef __NR_connect
#define __NR_connect 203
#endif
#ifndef __NR_getsockopt
#define __NR_getsockopt 209
#endif
#ifndef __NR_accept
#define __NR_accept 202
#endif
#ifndef __NR_getsockname
#define __NR_getsockname 204
#endif
#ifndef __NR_getpeername
#define __NR_getpeername 205
#endif
#ifndef __NR_sendto
#define __NR_sendto 206
#endif
#ifndef __NR_accept4
#define __NR_accept4 242
#endif
#ifndef __NR_munmap
#define __NR_munmap 215
#endif
#ifndef __NR_execve
#define __NR_execve 221
#endif
#ifndef __NR_mmap
#define __NR_mmap 222
#endif
#ifndef __NR_mprotect
#define __NR_mprotect 226
#endif
#ifndef __NR_renameat2
#define __NR_renameat2 276
#endif
#ifndef __NR_execveat
#define __NR_execveat 281
#endif
#ifndef __NR_socket
#define __NR_socket 198
#endif
#ifndef __NR_socketpair
#define __NR_socketpair 199
#endif
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef NETLINK_AUDIT
#define NETLINK_AUDIT 9
#endif
#ifndef __NR_statx
#define __NR_statx 291
#endif
#ifndef __NR_rseq
#define __NR_rseq 293
#endif
#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup 425
#endif
#ifndef __NR_io_uring_enter
#define __NR_io_uring_enter 426
#endif
#ifndef __NR_io_uring_register
#define __NR_io_uring_register 427
#endif
#ifndef __NR_clone3
#define __NR_clone3 435
#endif
#ifndef __NR_openat2
#define __NR_openat2 437
#endif
#ifndef __NR_faccessat2
#define __NR_faccessat2 439
#endif
#ifndef __NR_fchmodat2
#define __NR_fchmodat2 452
#endif
#ifndef __NR_umask
#define __NR_umask 166
#endif

/* Remaining path/metadata syscalls from the arm64 (asm-generic) table.  The
   fallback values are the arm64 numbers; a header that already knows the
   syscall keeps its own value, so the same source builds against any kernel
   headers that describe the syscall.  Pure-fd syscalls (fstatfs, fchdir,
   fsync, ...) deliberately stay out: a guest fd is already a host fd. */
#ifndef __NR_setxattr
#define __NR_setxattr 5
#endif
#ifndef __NR_lsetxattr
#define __NR_lsetxattr 6
#endif
#ifndef __NR_getxattr
#define __NR_getxattr 8
#endif
#ifndef __NR_lgetxattr
#define __NR_lgetxattr 9
#endif
#ifndef __NR_listxattr
#define __NR_listxattr 11
#endif
#ifndef __NR_llistxattr
#define __NR_llistxattr 12
#endif
#ifndef __NR_removexattr
#define __NR_removexattr 14
#endif
#ifndef __NR_lremovexattr
#define __NR_lremovexattr 15
#endif
#ifndef __NR_lookup_dcookie
#define __NR_lookup_dcookie 18
#endif
#ifndef __NR_umount2
#define __NR_umount2 39
#endif
#ifndef __NR_mount
#define __NR_mount 40
#endif
#ifndef __NR_pivot_root
#define __NR_pivot_root 41
#endif
#ifndef __NR_chroot
#define __NR_chroot 51
#endif
#ifndef __NR_quotactl
#define __NR_quotactl 60
#endif
#ifndef __NR_acct
#define __NR_acct 89
#endif
#ifndef __NR_swapon
#define __NR_swapon 224
#endif
#ifndef __NR_swapoff
#define __NR_swapoff 225
#endif
#ifndef __NR_fanotify_mark
#define __NR_fanotify_mark 263
#endif
#ifndef __NR_name_to_handle_at
#define __NR_name_to_handle_at 264
#endif
#ifndef __NR_open_by_handle_at
#define __NR_open_by_handle_at 265
#endif
#ifndef __NR_open_tree
#define __NR_open_tree 428
#endif
#ifndef __NR_move_mount
#define __NR_move_mount 429
#endif
#ifndef __NR_fsopen
#define __NR_fsopen 430
#endif
#ifndef __NR_fsconfig
#define __NR_fsconfig 431
#endif
#ifndef __NR_fsmount
#define __NR_fsmount 432
#endif
#ifndef __NR_fspick
#define __NR_fspick 433
#endif
#ifndef __NR_mount_setattr
#define __NR_mount_setattr 442
#endif
#ifndef __NR_quotactl_fd
#define __NR_quotactl_fd 443
#endif
#ifndef __NR_statmount
#define __NR_statmount 457
#endif
#ifndef __NR_listmount
#define __NR_listmount 458
#endif
#ifndef __NR_setxattrat
#define __NR_setxattrat 463
#endif
#ifndef __NR_getxattrat
#define __NR_getxattrat 464
#endif
#ifndef __NR_listxattrat
#define __NR_listxattrat 465
#endif
#ifndef __NR_removexattrat
#define __NR_removexattrat 466
#endif
#ifndef __NR_open_tree_attr
#define __NR_open_tree_attr 467
#endif
#ifndef __NR_file_getattr
#define __NR_file_getattr 468
#endif
#ifndef __NR_file_setattr
#define __NR_file_setattr 469
#endif
#ifndef __NR_fchroot
#define __NR_fchroot 472
#endif

#ifndef R_OK
#define R_OK 4
#define W_OK 2
#define X_OK 1
#endif

#define RAW_SVC0(nr) INTERNAL_SYSCALL_RAW_SVC((nr), 0)
#define RAW_SVC1(nr, a0) INTERNAL_SYSCALL_RAW_SVC((nr), 1, (a0))
#define RAW_SVC2(nr, a0, a1) INTERNAL_SYSCALL_RAW_SVC((nr), 2, (a0), (a1))
#define RAW_SVC3(nr, a0, a1, a2) INTERNAL_SYSCALL_RAW_SVC((nr), 3, (a0), (a1), (a2))
#define RAW_SVC4(nr, a0, a1, a2, a3) INTERNAL_SYSCALL_RAW_SVC((nr), 4, (a0), (a1), (a2), (a3))
#define RAW_SVC5(nr, a0, a1, a2, a3, a4) INTERNAL_SYSCALL_RAW_SVC((nr), 5, (a0), (a1), (a2), (a3), (a4))
#define RAW_SVC6(nr, a0, a1, a2, a3, a4, a5) INTERNAL_SYSCALL_RAW_SVC((nr), 6, (a0), (a1), (a2), (a3), (a4), (a5))

/* OHOS_PATCHED: the app sandbox kernel ignores umask when it creates files and
   directories, so track umask(2) here and mask creation modes in this gate. */
static mode_t g_umask_val;
static int g_umask_ready;

static mode_t
sg_effective_umask (void)
{
  if (!g_umask_ready)
    {
      long prev = RAW_SVC1 (__NR_umask, 0);
      if (prev >= 0)
        {
          RAW_SVC1 (__NR_umask, prev);
          g_umask_val = (mode_t) prev;
        }
      g_umask_ready = 1;
    }
  return g_umask_val;
}

/* OHOS_PATCHED: .starshell_sym sidecar format, mirrored in
   native/c-runtime/shim/fs_shim_internal.h (SYM_SUFFIX / SYM_MAGIC) and in the
   _dl_ohos_open_sidecar copy emitted by scripts/glibc-ohos/apply_patches.py.
   Keep all three in sync. */
#define SG_SYM_SUFFIX ".starshell_sym"
#define SG_SYM_MAGIC "STARSHELL_SYM:"
#define SG_SYM_MAGIC_LEN 14
#define SG_PRCTL_JIT 0x6a6974L

struct sg_statx_ts {
  int64_t tv_sec;
  uint32_t tv_nsec;
  int32_t __reserved;
};

struct sg_statx {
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
  struct sg_statx_ts stx_atime;
  struct sg_statx_ts stx_btime;
  struct sg_statx_ts stx_ctime;
  struct sg_statx_ts stx_mtime;
  uint32_t stx_rdev_major;
  uint32_t stx_rdev_minor;
  uint32_t stx_dev_major;
  uint32_t stx_dev_minor;
  uint64_t stx_mnt_id;
  uint32_t stx_dio_mem_align;
  uint32_t stx_dio_offset_align;
  uint64_t __spare3[12];
};

struct sg_sockaddr_un {
  uint16_t sun_family;
  char sun_path[108];
};

/* Kernel layout of struct linux_dirent64, as returned by getdents64. */
struct sg_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};
#define SG_DIRENT64_HDR 19
_Static_assert (__builtin_offsetof (struct sg_dirent64, d_name) == SG_DIRENT64_HDR,
                "linux_dirent64 d_name offset");

struct sg_ucred {
  int32_t pid;
  uint32_t uid;
  uint32_t gid;
};

/* Kernel layout of struct open_how (openat2). */
struct sg_open_how {
  uint64_t flags;
  uint64_t mode;
  uint64_t resolve;
};

struct starshell_gate_hooks {
  long (*execve_hook)(const char *path, char *const argv[], char *const envp[]);
  long (*tty_open_hook)(const char *guest_path, int flags, mode_t mode, int *handled);
  long (*ioctl_hook)(int fd, unsigned long req, void *arg, int *handled);
  void (*close_hook)(int fd);
  /* Invoked guest spelling of the execve() path, reported right before
     execve_hook: the shim runs shebang scripts through the interpreter and
     must pass the *invoked* name (addgroup -> adduser dispatch). */
  void (*exec_name_hook)(const char *guest_path);
};

#if !IS_IN (rtld)
static struct starshell_gate_hooks g_hooks;
static int g_hooks_set;

void
__starshell_register_hooks (const struct starshell_gate_hooks *hooks)
{
  if (hooks)
    {
      g_hooks = *hooks;
      __atomic_store_n (&g_hooks_set, 1, __ATOMIC_RELEASE);
    }
}
#endif

/* Close one guest descriptor through the registered close hook so vpty
   bookkeeping sees every fd that really goes away, including the batches
   close_range(2) emulation closes. */
static long
sg_close_guest_fd (long fd)
{
#if !IS_IN (rtld)
  if (__atomic_load_n (&g_hooks_set, __ATOMIC_ACQUIRE) && g_hooks.close_hook)
    g_hooks.close_hook ((int) fd);
#endif
  return RAW_SVC1 (__NR_close, fd);
}

extern char **__environ;

static char g_sysroot[512];
static size_t g_sysroot_len;
static char g_glibc_dir[512];
static size_t g_glibc_dir_len;
static char g_self_exe[512];
static int g_fake_root = -1;
static uint32_t g_v_ruid, g_v_euid, g_v_suid, g_v_fsuid;
static uint32_t g_v_rgid, g_v_egid, g_v_sgid, g_v_fsgid;
static uint32_t g_v_groups[32];
static int g_v_ngroups = 1;
static int g_vuid_inited = 0;

#define SG_MAX_BIND_MOUNTS 16
struct sg_bind_mount {
  char guest[256];
  size_t guest_len;
  char host[512];
  size_t host_len;
  int readonly;
};
static struct sg_bind_mount g_bind_mounts[SG_MAX_BIND_MOUNTS];
static int g_bind_mount_count = -1;

static size_t
sg_strlen (const char *s)
{
  size_t n = 0;
  if (!s)
    return 0;
  while (s[n])
    n++;
  return n;
}

static int
sg_strcmp (const char *a, const char *b)
{
  while (*a && *a == *b)
    {
      a++;
      b++;
    }
  return (unsigned char)*a - (unsigned char)*b;
}

static int
sg_strncmp (const char *a, const char *b, size_t n)
{
  for (size_t i = 0; i < n; i++)
    {
      if (a[i] != b[i] || a[i] == '\0')
        return (unsigned char)a[i] - (unsigned char)b[i];
    }
  return 0;
}

typedef uint64_t __attribute__((may_alias, aligned(1))) sg_u64_ua;

static void
sg_memcpy (void *dst, const void *src, size_t n)
{
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  while (n >= 8)
    {
      *(sg_u64_ua *)d = *(const sg_u64_ua *)s;
      d += 8;
      s += 8;
      n -= 8;
    }
  while (n--)
    *d++ = *s++;
}

static void
sg_memmove (void *dst, const void *src, size_t n)
{
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d == s || n == 0)
    return;
  if (d < s || d >= s + n)
    {
      sg_memcpy (d, s, n);
      return;
    }
  d += n;
  s += n;
  while (n--)
    *--d = *--s;
}

static void
sg_memset (void *dst, int c, size_t n)
{
  unsigned char *d = (unsigned char *)dst;
  unsigned char b = (unsigned char)c;
  if (n >= 8)
    {
      uint64_t w = (uint64_t)b * 0x0101010101010101ULL;
      while (n >= 8)
        {
          *(sg_u64_ua *)d = w;
          d += 8;
          n -= 8;
        }
    }
  while (n--)
    *d++ = b;
}

static size_t
sg_copy_str (char *dst, size_t cap, const char *src)
{
  if (!dst || cap == 0)
    return 0;
  if (!src)
    {
      dst[0] = '\0';
      return 0;
    }
  size_t i = 0;
  while (src[i] && i + 1 < cap)
    {
      dst[i] = src[i];
      i++;
    }
  dst[i] = '\0';
  return i;
}

static int
sg_append (char *dst, size_t cap, size_t *pos, const char *src, size_t len)
{
  if (*pos + len >= cap)
    return -ENAMETOOLONG;
  sg_memcpy (dst + *pos, src, len);
  *pos += len;
  dst[*pos] = '\0';
  return 0;
}

/* OHOS_PATCHED: lexical normalization of a guest-absolute path.  Collapse
   duplicate '/', "." and ".." components without ever crossing the root.
   Passthrough classification ("/proc", "/data", ...) must only see the
   normalized spelling: otherwise "/proc/../etc/passwd" is forwarded to the
   host filesystem as a passthrough path and escapes the sysroot. */
static int
sg_normalize_path (const char *in, char *out, size_t cap)
{
  if (!in || in[0] != '/')
    return -EINVAL;
  if (cap < 2)
    return -ENAMETOOLONG;
  size_t o = 0;
  out[o++] = '/';
  out[o] = '\0';
  const char *p = in;
  while (*p)
    {
      while (*p == '/')
        p++;
      if (!*p)
        break;
      const char *start = p;
      while (*p && *p != '/')
        p++;
      size_t len = (size_t) (p - start);
      if (len == 1 && start[0] == '.')
        continue;
      if (len == 2 && start[0] == '.' && start[1] == '.')
        {
          while (o > 1 && out[o - 1] != '/')
            o--;
          if (o > 1)
            o--;
          out[o] = '\0';
          continue;
        }
      if (o != 1)
        {
          if (o + 1 >= cap)
            return -ENAMETOOLONG;
          out[o++] = '/';
        }
      if (o + len >= cap)
        return -ENAMETOOLONG;
      sg_memcpy (out + o, start, len);
      o += len;
      out[o] = '\0';
    }
  return 0;
}

/* Guest spelling of the path handed to the execve()/execveat() currently being
   dispatched.  POSIX runs a shebang script through its interpreter and passes
   the *invoked* name, which tools dispatch on: Debian's /usr/sbin/addgroup is a
   symlink to adduser and only behaves as addgroup while that name survives.
   Path virtualisation resolves the symlink sidecar before the loader sees the
   path, so remember the spelling here for the script runner. */
static char sg_exec_guest_path[PATH_MAX];
static int sg_exec_guest_path_valid;

static void
sg_note_exec_guest_path (const char *pathname)
{
  if (!pathname || pathname[0] != '/')
    {
      sg_exec_guest_path_valid = 0;
      return;
    }
  sg_copy_str (sg_exec_guest_path, sizeof (sg_exec_guest_path), pathname);
  sg_exec_guest_path_valid = 1;
}

static const char *
sg_find_env (const char *key, size_t key_len)
{
  char **env = __environ;
  if (!env)
    return NULL;
  for (size_t i = 0; env[i] != NULL; i++)
    {
      if (sg_strncmp (env[i], key, key_len) == 0)
        return env[i] + key_len;
    }
  return NULL;
}

static const char *
sg_parse_u32_colon (const char *s, uint32_t *out)
{
  if (!s || *s < '0' || *s > '9')
    return NULL;
  uint32_t v = 0;
  while (*s >= '0' && *s <= '9')
    {
      v = v * 10u + (uint32_t)(*s - '0');
      s++;
    }
  *out = v;
  return (*s == ':') ? (s + 1) : s;
}

static size_t
sg_fmt_u32 (char *buf, size_t cap, uint32_t v)
{
  char tmp[16];
  int n = 0;
  if (v == 0)
    tmp[n++] = '0';
  else
    {
      while (v > 0 && n < 16)
        {
          tmp[n++] = (char)('0' + (v % 10u));
          v /= 10u;
        }
    }
  size_t pos = 0;
  while (n > 0 && pos < cap)
    buf[pos++] = tmp[--n];
  return pos;
}

static void
sg_parse_bind_mounts (const char *spec)
{
  int count = 0;
  if (!spec || !*spec)
    {
      __atomic_store_n (&g_bind_mount_count, 0, __ATOMIC_RELEASE);
      return;
    }
  const char *p = spec;
  while (*p && count < SG_MAX_BIND_MOUNTS)
    {
      while (*p == ',' || *p == ' ')
        p++;
      if (!*p)
        break;
      const char *eq = p;
      while (*eq && *eq != '=' && *eq != ',')
        eq++;
      if (*eq != '=')
        {
          while (*p && *p != ',')
            p++;
          continue;
        }
      size_t glen = (size_t)(eq - p);
      const char *hstart = eq + 1;
      const char *hend = hstart;
      while (*hend && *hend != ',' && *hend != ':')
        hend++;
      size_t hlen = (size_t)(hend - hstart);
      int ro = 0;
      const char *next = hend;
      if (*next == ':')
        {
          next++;
          if (sg_strncmp (next, "ro", 2) == 0 &&
              (next[2] == '\0' || next[2] == ','))
            ro = 1;
          while (*next && *next != ',')
            next++;
        }
      if (glen > 0 && glen < sizeof (g_bind_mounts[0].guest) &&
          hlen > 0 && hlen < sizeof (g_bind_mounts[0].host) &&
          p[0] == '/' && hstart[0] == '/')
        {
          struct sg_bind_mount *m = &g_bind_mounts[count];
          sg_memcpy (m->guest, p, glen);
          m->guest[glen] = '\0';
          while (glen > 1 && m->guest[glen - 1] == '/')
            m->guest[--glen] = '\0';
          m->guest_len = glen;

          sg_memcpy (m->host, hstart, hlen);
          m->host[hlen] = '\0';
          while (hlen > 1 && m->host[hlen - 1] == '/')
            m->host[--hlen] = '\0';
          m->host_len = hlen;
          m->readonly = ro;
          count++;
        }
      p = next;
    }
  __atomic_store_n (&g_bind_mount_count, count, __ATOMIC_RELEASE);
}

static void
sg_refresh_env (void)
{
  if (!__environ)
    return;
  if (g_sysroot_len == 0)
    {
      const char *sr = sg_find_env ("STARSHELL_SYSROOT=", 18);
      if (sr && sr[0] == '/')
        {
          size_t len = sg_copy_str (g_sysroot, sizeof (g_sysroot), sr);
          while (len > 1 && g_sysroot[len - 1] == '/')
            g_sysroot[--len] = '\0';
          g_sysroot_len = len;
        }
    }
  if (g_glibc_dir_len == 0)
    {
      const char *gd = sg_find_env ("STARSHELL_GLIBC_DIR=", 20);
      if (gd && gd[0] == '/')
        {
          size_t len = sg_copy_str (g_glibc_dir, sizeof (g_glibc_dir), gd);
          while (len > 1 && g_glibc_dir[len - 1] == '/')
            g_glibc_dir[--len] = '\0';
          g_glibc_dir_len = len;
        }
    }
  if (g_self_exe[0] == '\0')
    {
      const char *se = sg_find_env ("STARSHELL_SELF_EXE=", 19);
      if (se && se[0] == '/')
        sg_copy_str (g_self_exe, sizeof (g_self_exe), se);
    }
  if (g_fake_root < 0)
    {
      const char *fr = sg_find_env ("STARSHELL_FAKE_ROOT=", 20);
      if (fr)
        g_fake_root = (fr[0] != '\0' && fr[0] != '0') ? 1 : 0;
    }
  if (!__atomic_load_n (&g_vuid_inited, __ATOMIC_ACQUIRE))
    {
      const char *vu = sg_find_env ("STARSHELL_VUID=", 15);
      if (vu && *vu)
        {
          uint32_t r = 0, e = 0, s = 0, rg = 0, eg = 0, sgv = 0;
          const char *p = sg_parse_u32_colon (vu, &r);
          if (p) p = sg_parse_u32_colon (p, &e);
          if (p) p = sg_parse_u32_colon (p, &s);
          if (p) p = sg_parse_u32_colon (p, &rg);
          if (p) p = sg_parse_u32_colon (p, &eg);
          if (p) (void)sg_parse_u32_colon (p, &sgv);
          g_v_ruid = r; g_v_euid = e; g_v_suid = s; g_v_fsuid = e;
          g_v_rgid = rg; g_v_egid = eg; g_v_sgid = sgv; g_v_fsgid = eg;
        }
      __atomic_store_n (&g_vuid_inited, 1, __ATOMIC_RELEASE);
    }
  if (__atomic_load_n (&g_bind_mount_count, __ATOMIC_ACQUIRE) < 0)
    sg_parse_bind_mounts (sg_find_env ("STARSHELL_BIND_MOUNTS=", 22));
}

static int
sg_is_fake_root (void)
{
  if (g_fake_root < 0)
    sg_refresh_env ();
  return g_fake_root > 0;
}

static int
sg_is_passthrough (const char *path)
{
  if (!path || path[0] != '/')
    return 1;
  static const char *const prefixes[] = {
    "/data/", "/proc/", "/sys/", "/dev/", "/storage/", "/mnt/", "/system/", "/vendor/"
  };
  for (size_t i = 0; i < sizeof (prefixes) / sizeof (prefixes[0]); i++)
    {
      size_t plen = sg_strlen (prefixes[i]);
      if (sg_strncmp (path, prefixes[i], plen) == 0)
        return 1;
      if (sg_strncmp (path, prefixes[i], plen - 1) == 0 && path[plen - 1] == '\0')
        return 1;
    }
  if (g_sysroot_len > 0 && sg_strncmp (path, g_sysroot, g_sysroot_len) == 0 &&
      (path[g_sysroot_len] == '/' || path[g_sysroot_len] == '\0'))
    return 1;
  if (g_glibc_dir_len > 0 && sg_strncmp (path, g_glibc_dir, g_glibc_dir_len) == 0 &&
      (path[g_glibc_dir_len] == '/' || path[g_glibc_dir_len] == '\0'))
    return 1;
  return 0;
}

static void
sg_strip_sysroot (char *path)
{
  if (!path || g_sysroot_len == 0)
    return;
  if (sg_strncmp (path, g_sysroot, g_sysroot_len) == 0 &&
      (path[g_sysroot_len] == '/' || path[g_sysroot_len] == '\0'))
    {
      size_t rest = sg_strlen (path + g_sysroot_len);
      for (size_t i = 0; i <= rest; i++)
        path[i] = path[g_sysroot_len + i];
      if (path[0] == '\0')
        {
          path[0] = '/';
          path[1] = '\0';
        }
    }
}

/* Merged-/usr top links.  The fold below is only a shortcut: the staged rootfs
   may instead describe /bin, /sbin, /lib, /lib64 as .starshell_sym sidecars (or
   as real host directories), and then the generic component walk in
   sg_resolve_host_full has to follow whatever target the image really has. */
struct sg_merged_prefix
{
  const char *from;
  size_t flen;
  const char *to;
  size_t tlen;
};

static const struct sg_merged_prefix sg_merged_prefixes[] = {
  { "/bin/", 5, "/usr/bin/", 9 },
  { "/sbin/", 6, "/usr/sbin/", 10 },
  { "/lib/", 5, "/usr/lib/", 9 },
  { "/lib64/", 7, "/usr/lib64/", 11 },
};

static int sg_merged_fold_applies (size_t idx);

static int
sg_bind_mount_translate (const char *use, char *out, size_t cap)
{
  if (g_bind_mount_count < 0)
    sg_refresh_env ();
  int best = -1;
  size_t best_len = 0;
  for (int i = 0; i < g_bind_mount_count; i++)
    {
      size_t gl = g_bind_mounts[i].guest_len;
      if (gl > best_len &&
          sg_strncmp (use, g_bind_mounts[i].guest, gl) == 0 &&
          (use[gl] == '\0' || use[gl] == '/'))
        {
          best = i;
          best_len = gl;
        }
    }
  if (best < 0)
    return 0;
  size_t pos = 0;
  if (sg_append (out, cap, &pos, g_bind_mounts[best].host,
                 g_bind_mounts[best].host_len) != 0)
    return -ENAMETOOLONG;
  const char *rest = use + g_bind_mounts[best].guest_len;
  if (*rest && sg_append (out, cap, &pos, rest, sg_strlen (rest)) != 0)
    return -ENAMETOOLONG;
  out[pos] = '\0';
  return 1;
}

static int
sg_bind_host_is_ro (const char *host_path)
{
  int bcount = __atomic_load_n (&g_bind_mount_count, __ATOMIC_ACQUIRE);
  if (!host_path || bcount <= 0)
    return 0;
  for (int i = 0; i < bcount; i++)
    {
      if (!g_bind_mounts[i].readonly)
        continue;
      size_t hl = g_bind_mounts[i].host_len;
      if (sg_strncmp (host_path, g_bind_mounts[i].host, hl) == 0 &&
          (host_path[hl] == '\0' || host_path[hl] == '/'))
        return 1;
    }
  return 0;
}

static int
sg_guest_to_host_merged (const char *path, char *out, size_t cap)
{
  /* Resolve "." / ".." / "//" lexically before deciding passthrough, so any
     spelling of an escape attempt is classified by its real guest location. */
  char normalized[PATH_MAX];
  const char *use = path;
  if (path && path[0] == '/')
    {
      int nrc = sg_normalize_path (path, normalized, sizeof (normalized));
      if (nrc != 0)
        return nrc;
      use = normalized;
    }
  if (use && use[0] == '/')
    {
      int brc = sg_bind_mount_translate (use, out, cap);
      if (brc < 0)
        return brc;
      if (brc > 0)
        return 0;
    }
  if (!use || use[0] != '/' || g_sysroot_len == 0 || sg_is_passthrough (use))
    {
      sg_copy_str (out, cap, use);
      return 0;
    }
  if (use[1] == '\0')
    {
      sg_copy_str (out, cap, g_sysroot);
      return 0;
    }
  size_t pos = 0;
  if (sg_append (out, cap, &pos, g_sysroot, g_sysroot_len) != 0)
    return -ENAMETOOLONG;
  for (size_t i = 0;
       i < sizeof (sg_merged_prefixes) / sizeof (sg_merged_prefixes[0]); i++)
    {
      if (sg_strncmp (use, sg_merged_prefixes[i].from,
                      sg_merged_prefixes[i].flen) == 0
          && sg_merged_fold_applies (i))
        {
          if (sg_append (out, cap, &pos, sg_merged_prefixes[i].to,
                         sg_merged_prefixes[i].tlen) != 0)
            return -ENAMETOOLONG;
          const char *tail = use + sg_merged_prefixes[i].flen;
          return sg_append (out, cap, &pos, tail, sg_strlen (tail));
        }
    }
  return sg_append (out, cap, &pos, use, sg_strlen (use));
}

static __attribute__((noinline)) int
sg_read_sidecar_host (const char *host_path, char *target, size_t cap)
{
  char side[PATH_MAX];
  size_t pos = sg_copy_str (side, sizeof (side), host_path);
  if (sg_append (side, sizeof (side), &pos, SG_SYM_SUFFIX, sizeof (SG_SYM_SUFFIX) - 1) != 0)
    return -ENAMETOOLONG;
  long fd = RAW_SVC4 (__NR_openat, AT_FDCWD, (long)side, O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0)
    return (int)fd;
  char buf[PATH_MAX + 32];
  long n = RAW_SVC3 (63 /* __NR_read */, fd, (long)buf, sizeof (buf) - 1);
  RAW_SVC1 (__NR_close, fd);
  if (n <= SG_SYM_MAGIC_LEN)
    return -ENOENT;
  buf[n] = '\0';
  if (sg_strncmp (buf, SG_SYM_MAGIC, SG_SYM_MAGIC_LEN) != 0)
    return -ENOENT;
  sg_copy_str (target, cap, buf + SG_SYM_MAGIC_LEN);
  return 0;
}

/* Does the host path stand for a guest symlink stored as a sidecar? */
static int
sg_host_is_sidecar (const char *host)
{
  char target[PATH_MAX];
  return sg_read_sidecar_host (host, target, sizeof (target)) == 0;
}

/* Decide whether one hardcoded merged-/usr fold still describes the staged
   rootfs.  A .starshell_sym sidecar for the top link is authoritative: keep the
   fold only when its target is the folded destination, so an image whose /bin
   points elsewhere keeps resolving through the generic component walk.  A real
   host entry at the unmerged location also wins (non-merged images).  With
   neither, the image predates sidecar staging and the fold is the only layout
   that exists.  The layout is fixed before a process starts, so probe once. */
static int
sg_merged_fold_applies (size_t idx)
{
  static signed char cache[sizeof (sg_merged_prefixes)
                           / sizeof (sg_merged_prefixes[0])];
  static int ready;

  if (!ready)
    {
      for (size_t i = 0;
           i < sizeof (sg_merged_prefixes) / sizeof (sg_merged_prefixes[0]); i++)
        cache[i] = -1;
      ready = 1;
    }
  if (cache[idx] >= 0)
    return cache[idx];

  const struct sg_merged_prefix *m = &sg_merged_prefixes[idx];
  char link[PATH_MAX];
  size_t pos = sg_copy_str (link, sizeof (link), g_sysroot);
  int fold;
  if (sg_append (link, sizeof (link), &pos, m->from, m->flen - 1) != 0)
    fold = 1;
  else
    {
      char target[PATH_MAX];
      if (sg_read_sidecar_host (link, target, sizeof (target)) == 0)
        {
          const char *t = target;
          while (*t == '/')
            t++;
          size_t tlen = sg_strlen (t);
          size_t want = m->tlen - 1;
          fold = (tlen == want && sg_strncmp (t, m->to + 1, want) == 0);
        }
      else
        {
          struct stat st;
          fold = RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)link, (long)&st,
                           AT_SYMLINK_NOFOLLOW) != 0;
        }
    }
  cache[idx] = (signed char)fold;
  return fold;
}

static int
sg_check_proc_self_exe (const char *path, char *out, size_t cap)
{
  if (!path || g_self_exe[0] == '\0')
    return 0;
  if (sg_strcmp (path, "/proc/self/exe") == 0)
    {
      sg_copy_str (out, cap, g_self_exe);
      return 1;
    }
  if (sg_strncmp (path, "/proc/", 6) == 0)
    {
      long pid = RAW_SVC0 (__NR_getpid);
      char expect[64];
      char num[24];
      size_t nlen = 0;
      long v = pid;
      if (v <= 0)
        return 0;
      char rev[24];
      size_t r = 0;
      while (v > 0 && r < sizeof (rev))
        {
          rev[r++] = (char)('0' + (v % 10));
          v /= 10;
        }
      size_t pos = sg_copy_str (expect, sizeof (expect), "/proc/");
      while (r > 0 && nlen < sizeof (num))
        num[nlen++] = rev[--r];
      if (sg_append (expect, sizeof (expect), &pos, num, nlen) == 0 &&
          sg_append (expect, sizeof (expect), &pos, "/exe", 4) == 0 &&
          sg_strcmp (path, expect) == 0)
        {
          sg_copy_str (out, cap, g_self_exe);
          return 1;
        }
    }
  return 0;
}

static int
sg_read_link_or_sidecar (const char *host_cand, char *target, size_t cap)
{
  if (sg_check_proc_self_exe (host_cand, target, cap))
    return 0;
  if (sg_read_sidecar_host (host_cand, target, cap) == 0)
    return 0;
  long n = RAW_SVC4 (__NR_readlinkat, AT_FDCWD, (long)host_cand, (long)target, (long)(cap - 1));
  if (n >= 0)
    {
      target[n] = '\0';
      sg_strip_sysroot (target);
      return 0;
    }
  return -1;
}

/* OHOS_PATCHED: fast path for sg_resolve_host_full.  When the whole host path
   already exists and is not a symlink, no .starshell_sym probe and no
   per-component readlinkat are needed: one fstatat replaces 2N failing syscalls
   on the common plain-file case.  Anything uncertain (missing, symlink, "." or
   ".." component, relative) returns 0 and the caller falls back to the
   component walk, so resolution semantics are unchanged.  The "." / ".." guard
   also preserves the sysroot clamp that only the slow path performs. */
static int
sg_direct_host_usable (const char *host_abs, char *out, size_t cap)
{
  if (!host_abs || host_abs[0] != '/')
    return 0;
  const char *p = host_abs;
  while (*p)
    {
      while (*p == '/')
        p++;
      const char *comp = p;
      while (*p && *p != '/')
        p++;
      size_t len = (size_t) (p - comp);
      if ((len == 1 && comp[0] == '.') ||
          (len == 2 && comp[0] == '.' && comp[1] == '.'))
        return 0;
    }
  struct stat st;
  if (RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)host_abs, (long)&st,
                AT_SYMLINK_NOFOLLOW) != 0)
    return 0;
  if (S_ISLNK (st.st_mode))
    return 0;
  sg_copy_str (out, cap, host_abs);
  return 1;
}

static __attribute__((noinline)) int
sg_resolve_host_full (const char *host_abs, char *out, size_t cap)
{
  if (!host_abs || host_abs[0] != '/')
    {
      sg_copy_str (out, cap, host_abs ? host_abs : "");
      return 0;
    }
  if (sg_direct_host_usable (host_abs, out, cap))
    return 0;
  char resolved[PATH_MAX];
  char remaining[PATH_MAX];
  resolved[0] = '\0';
  size_t rpos = 0;
  sg_copy_str (remaining, sizeof (remaining), host_abs);

  int hops = 0;
  char *p = remaining;
  while (*p)
    {
      while (*p == '/')
        p++;
      if (!*p)
        break;
      char *st = p;
      while (*p && *p != '/')
        p++;
      size_t len = (size_t)(p - st);
      if (len >= NAME_MAX)
        len = NAME_MAX - 1;
      char comp[NAME_MAX];
      sg_memcpy (comp, st, len);
      comp[len] = '\0';

      if (comp[0] == '.' && comp[1] == '\0')
        continue;
      if (comp[0] == '.' && comp[1] == '.' && comp[2] == '\0')
        {
          if (g_sysroot_len > 0 && rpos == g_sysroot_len &&
              sg_strncmp (resolved, g_sysroot, g_sysroot_len) == 0)
            continue;
          while (rpos > 0 && resolved[rpos - 1] != '/')
            rpos--;
          if (rpos > 0)
            rpos--;
          resolved[rpos] = '\0';
          continue;
        }

      char cand[PATH_MAX];
      size_t cpos = sg_copy_str (cand, sizeof (cand), resolved);
      if (sg_append (cand, sizeof (cand), &cpos, "/", 1) != 0 ||
          sg_append (cand, sizeof (cand), &cpos, comp, len) != 0)
        return -ENAMETOOLONG;

      char target[PATH_MAX];
      if (sg_read_link_or_sidecar (cand, target, sizeof (target)) == 0)
        {
          if (++hops > 40)
            return -ELOOP;
          char next_rem[PATH_MAX];
          size_t npos = sg_copy_str (next_rem, sizeof (next_rem), target);
          if (*p && sg_append (next_rem, sizeof (next_rem), &npos, p, sg_strlen (p)) != 0)
            return -ENAMETOOLONG;
          if (target[0] == '/')
            {
              if (sg_guest_to_host_merged (next_rem, remaining, sizeof (remaining)) != 0)
                return -ENAMETOOLONG;
              resolved[0] = '\0';
              rpos = 0;
            }
          else
            {
              sg_copy_str (remaining, sizeof (remaining), next_rem);
            }
          p = remaining;
          continue;
        }
      if (sg_append (resolved, sizeof (resolved), &rpos, "/", 1) != 0 ||
          sg_append (resolved, sizeof (resolved), &rpos, comp, len) != 0)
        return -ENAMETOOLONG;
    }
  if (rpos == 0)
    {
      resolved[0] = '/';
      resolved[1] = '\0';
    }
  sg_copy_str (out, cap, resolved);
  return 0;
}

/* Host absolute path of an open directory fd, via /proc/self/fd/<fd>.
   Used by the getdents64 filter to turn a sidecar entry name into the host
   path the gate would have seen for its base entry. */
static int
sg_fd_host_path (int fd, char *out, size_t cap)
{
  if (fd < 0 || cap == 0)
    return -EBADF;
  char pfd[64];
  char rev[24];
  int v = fd;
  size_t r = 0;
  if (v == 0)
    rev[r++] = '0';
  while (v > 0 && r < sizeof (rev))
    {
      rev[r++] = (char)('0' + (v % 10));
      v /= 10;
    }
  size_t ppos = sg_copy_str (pfd, sizeof (pfd), "/proc/self/fd/");
  while (r > 0 && ppos + 1 < sizeof (pfd))
    pfd[ppos++] = rev[--r];
  pfd[ppos] = '\0';
  long n = RAW_SVC4 (__NR_readlinkat, AT_FDCWD, (long)pfd, (long)out,
                     (long)(cap - 1));
  if (n < 0)
    return (int)n;
  if ((size_t)n >= cap)
    return -ENAMETOOLONG;
  out[n] = '\0';
  return 0;
}

static int
sg_dirfd_to_host (int dirfd, const char *pathname, char *raw_out, size_t cap)
{
  if (!pathname)
    return -EFAULT;
  if (!*pathname)
    return -ENOENT;
  if (pathname[0] == '/')
    return sg_guest_to_host_merged (pathname, raw_out, cap);

  char base[PATH_MAX];
  if (dirfd == AT_FDCWD)
    {
      long rc = RAW_SVC2 (__NR_getcwd, (long)base, sizeof (base));
      if (rc < 0)
        return (int)rc;
    }
  else
    {
      if (sg_fd_host_path (dirfd, base, sizeof (base)) != 0)
        return -EBADF;
    }
  size_t bpos = sg_copy_str (raw_out, cap, base);
  if (bpos > 1 && raw_out[bpos - 1] == '/')
    raw_out[--bpos] = '\0';
  if (sg_append (raw_out, cap, &bpos, "/", 1) != 0)
    return -ENAMETOOLONG;
  return sg_append (raw_out, cap, &bpos, pathname, sg_strlen (pathname));
}

static int
sg_resolve_path (int dirfd, const char *pathname, int follow_last, char *host_out, size_t cap)
{
  if (!pathname)
    return -EFAULT;
  if (!*pathname)
    return -ENOENT;
  /* Map /dev/fd/... -> /proc/self/fd/... for bash process substitution. */
  if (sg_strncmp (pathname, "/dev/fd/", 8) == 0)
    {
      size_t pos = sg_copy_str (host_out, cap, "/proc/self/fd/");
      return sg_append (host_out, cap, &pos, pathname + 8, sg_strlen (pathname + 8));
    }
  char raw[PATH_MAX];
  int rc = sg_dirfd_to_host (dirfd, pathname, raw, sizeof (raw));
  if (rc != 0)
    return rc;
  if (follow_last)
    return sg_resolve_host_full (raw, host_out, cap);

  char *last_slash = NULL;
  for (char *q = raw; *q; q++)
    {
      if (*q == '/')
        last_slash = q;
    }
  if (!last_slash || last_slash == raw)
    {
      sg_copy_str (host_out, cap, raw);
      return 0;
    }
  *last_slash = '\0';
  const char *leaf = last_slash + 1;
  char parent[PATH_MAX];
  if (sg_direct_host_usable (raw, parent, sizeof (parent)))
    rc = 0;
  else
    rc = sg_resolve_host_full (raw, parent, sizeof (parent));
  if (rc != 0)
    return rc;
  size_t ppos = sg_copy_str (host_out, cap, parent);
  if (!(ppos == 1 && host_out[0] == '/'))
    {
      if (sg_append (host_out, cap, &ppos, "/", 1) != 0)
        return -ENAMETOOLONG;
    }
  return sg_append (host_out, cap, &ppos, leaf, sg_strlen (leaf));
}

static int
sg_try_glibc_redirect (const char *pathname, char *out, size_t cap)
{
  if (!pathname || pathname[0] != '/' || g_glibc_dir_len == 0)
    return 0;
  const char *name = NULL;
  if (sg_strncmp (pathname, "/lib/aarch64-linux-gnu/", 23) == 0)
    name = pathname + 23;
  else if (sg_strncmp (pathname, "/usr/lib/aarch64-linux-gnu/", 27) == 0)
    name = pathname + 27;
  else if (sg_strncmp (pathname, "/lib/", 5) == 0)
    name = pathname + 5;
  else if (sg_strncmp (pathname, "/usr/lib/", 9) == 0)
    name = pathname + 9;
  if (!name || !*name)
    return 0;
  for (const char *q = name; *q; q++)
    {
      if (*q == '/')
        return 0;
    }
  size_t pos = sg_copy_str (out, cap, g_glibc_dir);
  if (sg_append (out, cap, &pos, "/", 1) != 0 ||
      sg_append (out, cap, &pos, name, sg_strlen (name)) != 0)
    return 0;
  return RAW_SVC4 (__NR_faccessat, AT_FDCWD, (long)out, F_OK, 0) == 0;
}

static uint64_t
sg_sidecar_ino (const char *path)
{
  uint64_t h = 1469598103934665603ULL;
  for (const unsigned char *p = (const unsigned char *)path; p && *p; p++)
    {
      h ^= *p;
      h *= 1099511628211ULL;
    }
  return h ? h : 1;
}

static void
sg_fake_stat_owner (struct stat *st)
{
  if (st && sg_is_fake_root ())
    {
      st->st_uid = 0;
      st->st_gid = 0;
    }
}

static int
sg_is_dev_pty_path (const char *p)
{
  if (!p)
    return 0;
  return sg_strcmp (p, "/dev/tty") == 0 || sg_strcmp (p, "/dev/ptmx") == 0 ||
         sg_strncmp (p, "/dev/pts/", 9) == 0;
}

static long
sg_gate_mmap (void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
  long rc = RAW_SVC6 (__NR_mmap, (long)addr, (long)len, prot, flags, fd, off);
  if (rc >= 0 || (unsigned long)rc <= (unsigned long)-4096L)
    return rc;
  if ((prot & PROT_EXEC) == 0)
    return rc;
  long err = -rc;
  if (err != EACCES && err != EPERM && err != ENOMEM && err != EINVAL)
    return rc;
  RAW_SVC5 (__NR_prctl, SG_PRCTL_JIT, 0, 0, 0, 0);
  rc = RAW_SVC6 (__NR_mmap, (long)addr, (long)len, prot, flags, fd, off);
  if (rc >= 0 || (unsigned long)rc <= (unsigned long)-4096L)
    return rc;
  if (-rc == EACCES || -rc == EPERM)
    {
      if (fd >= 0 && (flags & MAP_ANONYMOUS) == 0 && (prot & PROT_WRITE) == 0)
        {
          int aflags = MAP_PRIVATE | MAP_ANONYMOUS | (flags & MAP_FIXED);
          long anon = RAW_SVC6 (__NR_mmap, (long)addr, (long)len, PROT_READ | PROT_WRITE, aflags, -1, 0);
          if ((unsigned long)anon <= (unsigned long)-4096L)
            {
              size_t done = 0;
              while (done < len)
                {
                  long r = RAW_SVC4 (__NR_pread64, fd, anon + (long)done, (long)(len - done), off + (off_t)done);
                  if (r <= 0)
                    {
                      if (r == -EINTR)
                        continue;
                      break;
                    }
                  done += (size_t)r;
                }
              uintptr_t p = (uintptr_t)anon & ~63UL;
              uintptr_t end = (uintptr_t)anon + len;
              for (; p < end; p += 64)
                __asm__ volatile ("dc cvau, %0" :: "r" (p) : "memory");
              __asm__ volatile ("dsb ish" ::: "memory");
              for (p = (uintptr_t)anon & ~63UL; p < end; p += 64)
                __asm__ volatile ("ic ivau, %0" :: "r" (p) : "memory");
              __asm__ volatile ("dsb ish\n\tisb" ::: "memory");
              long mrc = RAW_SVC3 (__NR_mprotect, anon, (long)len, prot);
              if (mrc == 0)
                return anon;
              RAW_SVC2 (__NR_munmap, anon, (long)len);
            }
        }
    }
  return rc;
}

static long
sg_gate_mprotect (void *addr, size_t len, int prot)
{
  long rc = RAW_SVC3 (__NR_mprotect, (long)addr, (long)len, prot);
  if (rc == 0 || (prot & PROT_EXEC) == 0)
    return rc;
  long err = -rc;
  if (err != EACCES && err != EPERM && err != ENOMEM && err != EINVAL)
    return rc;
  RAW_SVC5 (__NR_prctl, SG_PRCTL_JIT, 0, 0, 0, 0);
  return RAW_SVC3 (__NR_mprotect, (long)addr, (long)len, prot);
}

#if !IS_IN (rtld)
static int
sg_host_exists (const char *host)
{
  struct stat st;
  return RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)host, (long)&st, AT_SYMLINK_NOFOLLOW) == 0;
}

static int
sg_host_is_dir (const char *host)
{
  struct stat st;
  if (RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)host, (long)&st, AT_SYMLINK_NOFOLLOW) < 0)
    return 0;
  return S_ISDIR (st.st_mode);
}

static int
sg_write_sidecar (const char *target, const char *host_link)
{
  char side[PATH_MAX];
  size_t pos = sg_copy_str (side, sizeof (side), host_link);
  if (sg_append (side, sizeof (side), &pos, SG_SYM_SUFFIX, sizeof (SG_SYM_SUFFIX) - 1) != 0)
    return -ENAMETOOLONG;
  long fd = RAW_SVC4 (__NR_openat, AT_FDCWD, (long)side, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0)
    return (int)fd;
  char payload[PATH_MAX + 32];
  size_t ppos = sg_copy_str (payload, sizeof (payload), SG_SYM_MAGIC);
  if (sg_append (payload, sizeof (payload), &ppos, target, sg_strlen (target)) != 0)
    {
      RAW_SVC1 (__NR_close, fd);
      return -ENAMETOOLONG;
    }
  long w = RAW_SVC3 (64 /* __NR_write */, fd, (long)payload, (long)ppos);
  RAW_SVC1 (__NR_close, fd);
  return w == (long)ppos ? 0 : -EIO;
}

static int
sg_copy_file_host (const char *src, const char *dst)
{
  long in = RAW_SVC4 (__NR_openat, AT_FDCWD, (long)src, O_RDONLY | O_CLOEXEC, 0);
  if (in < 0)
    return (int)in;
  struct stat st;
  mode_t mode = 0644;
  if (RAW_SVC2 (__NR_fstat, in, (long)&st) == 0)
    mode = st.st_mode & 0777;
  long out = RAW_SVC4 (__NR_openat, AT_FDCWD, (long)dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  if (out < 0)
    {
      RAW_SVC1 (__NR_close, in);
      return (int)out;
    }
  char buf[8192];
  for (;;)
    {
      long r = RAW_SVC3 (63 /* __NR_read */, in, (long)buf, sizeof (buf));
      if (r == 0)
        break;
      if (r < 0)
        {
          if (r == -EINTR)
            continue;
          RAW_SVC1 (__NR_close, in);
          RAW_SVC1 (__NR_close, out);
          return (int)r;
        }
      long off = 0;
      while (off < r)
        {
          long w = RAW_SVC3 (64 /* __NR_write */, out, (long)(buf + off), r - off);
          if (w < 0)
            {
              if (w == -EINTR)
                continue;
              RAW_SVC1 (__NR_close, in);
              RAW_SVC1 (__NR_close, out);
              return (int)w;
            }
          off += w;
        }
    }
  RAW_SVC1 (__NR_close, in);
  RAW_SVC1 (__NR_close, out);
  return 0;
}

/* OHOS_PATCHED: single-layer readdir.  The app sandbox denies symlink(2), so
   guest symlinks are stored as "<name>.starshell_sym" sidecar files and every
   directory listing would expose them.  Fold sidecars into the guest view at
   the syscall boundary instead of overriding readdir in userspace:
     - a real entry named "<name>" exists => hide the duplicate sidecar record;
     - no real entry                     => rename the record to "<name>" and
                                            mark it DT_LNK.
   Every d_reclen is bounds-checked; a malformed kernel buffer is returned
   unmodified rather than partially compacted.  Returns the new length. */
static long
sg_filter_getdents64 (int fd, char *buf, long len)
{
  long start = len;
  long rpos = 0;
  long wpos = 0;
  int dir_state = -1;
  char host_dir[PATH_MAX];

  while (rpos < start)
    {
      struct sg_dirent64 *d = (struct sg_dirent64 *)(buf + rpos);
      if (d->d_reclen < SG_DIRENT64_HDR || (d->d_reclen & 7) != 0
          || (long)d->d_reclen > start - rpos)
        return len;
      size_t maxname = (size_t)d->d_reclen - SG_DIRENT64_HDR;
      size_t nlen = 0;
      while (nlen < maxname && d->d_name[nlen] != '\0')
        nlen++;
      if (nlen == maxname)
        return len;

      int drop = 0;
      int rewrite = 0;
      size_t blen = 0;
      char base[PATH_MAX];
      size_t slen = sizeof (SG_SYM_SUFFIX) - 1;
      if (nlen > slen
          && sg_strncmp (d->d_name + nlen - slen, SG_SYM_SUFFIX, slen) == 0)
        {
          blen = nlen - slen;
          if (dir_state < 0)
            dir_state = sg_fd_host_path (fd, host_dir, sizeof (host_dir)) == 0;
          if (dir_state)
            {
              size_t bpos = sg_copy_str (base, sizeof (base), host_dir);
              if (!(bpos == 1 && base[0] == '/')
                  && sg_append (base, sizeof (base), &bpos, "/", 1) != 0)
                return len;
              if (sg_append (base, sizeof (base), &bpos, d->d_name, blen) != 0)
                return len;
              drop = sg_host_exists (base);
            }
          if (!drop)
            rewrite = 1;
        }

      unsigned short reclen = d->d_reclen;
      if (drop)
        {
          rpos += reclen;
          continue;
        }
      if (rewrite)
        {
          /* Expose the sidecar as the guest symlink it stands for. */
          d->d_name[blen] = '\0';
          d->d_type = DT_LNK;
          if (dir_state)
            d->d_ino = sg_sidecar_ino (base);
        }
      if (wpos != rpos)
        sg_memmove (buf + wpos, buf + rpos, reclen);
      wpos += reclen;
      rpos += reclen;
    }
  return wpos;
}

/* Translate an AF_UNIX sockaddr's guest path.  *applied is 1 when a remapped
   address must be used, 0 when the address is not a pathname address (abstract,
   unnamed or non-AF_UNIX), and a negative errno on failure: an unresolvable
   guest path must never be forwarded to the host unchanged. */
static int
sg_remap_unix_addr (const void *addr, uint32_t addrlen,
                    struct sg_sockaddr_un *un_out, uint32_t *len_out,
                    int *applied)
{
  *applied = 0;
  if (!addr || addrlen <= 2)
    return 0;
  const struct sg_sockaddr_un *un = (const struct sg_sockaddr_un *)addr;
  if (un->sun_family != 1 /* AF_UNIX */)
    return 0;
  size_t cap = (size_t)addrlen - 2;
  if (cap == 0 || un->sun_path[0] == '\0')
    return 0;
  size_t raw_len = 0;
  while (raw_len < cap && raw_len < PATH_MAX - 1 && un->sun_path[raw_len])
    raw_len++;
  if (raw_len == 0)
    return 0;
  if (raw_len >= PATH_MAX)
    return -ENAMETOOLONG;
  char guest_path[PATH_MAX];
  sg_memcpy (guest_path, un->sun_path, raw_len);
  guest_path[raw_len] = '\0';
  char remapped[PATH_MAX];
  int rrc = sg_resolve_path (AT_FDCWD, guest_path, 1, remapped,
                             sizeof (remapped));
  if (rrc != 0)
    return rrc;
  const char *use_path = remapped;
  char short_path[sizeof (un_out->sun_path)];
  size_t ulen = sg_strlen (remapped);
  if (ulen >= sizeof (un_out->sun_path) && g_sysroot_len > 8)
    {
      uint64_t h = sg_sidecar_ino (remapped);
      char files_dir[512];
      sg_copy_str (files_dir, sizeof (files_dir), g_sysroot);
      if (g_sysroot_len > 8 && sg_strcmp (files_dir + g_sysroot_len - 8, "/sysroot") == 0)
        files_dir[g_sysroot_len - 8] = '\0';
      size_t spos = sg_copy_str (short_path, sizeof (short_path), files_dir);
      if (sg_append (short_path, sizeof (short_path), &spos, "/s/", 3) == 0 &&
          spos + 16 < sizeof (short_path))
        {
          RAW_SVC3 (__NR_mkdirat, AT_FDCWD, (long)short_path, 0755);
          static const char hex[] = "0123456789abcdef";
          for (int i = 15; i >= 0; i--)
            short_path[spos + (size_t)(15 - i)] = hex[(h >> (i * 4)) & 0xf];
          short_path[spos + 16] = '\0';
          use_path = short_path;
          ulen = spos + 16;
        }
    }
  if (ulen >= sizeof (un_out->sun_path))
    return -ENAMETOOLONG;
  sg_memset (un_out, 0, sizeof (*un_out));
  un_out->sun_family = 1;
  sg_memcpy (un_out->sun_path, use_path, ulen + 1);
  *len_out = (uint32_t)(2 + ulen + 1);
  *applied = 1;
  return 0;
}

/* Map a host path returned in an AF_UNIX address back to guest form, so
   getsockname(2)/accept(2) never show the sysroot location.  Only addresses
   under the sysroot are rewritten: the long-path shortening directory used by
   sg_remap_unix_addr lives outside it and is left untouched. */
static void
sg_strip_unix_addr (void *addr, uint32_t *addrlen)
{
  if (!addr || !addrlen)
    return;
  uint32_t len = *addrlen;
  if (len <= 2 || len > (uint32_t)sizeof (struct sg_sockaddr_un))
    return;
  struct sg_sockaddr_un *un = (struct sg_sockaddr_un *)addr;
  if (un->sun_family != 1)
    return;
  size_t cap = (size_t)len - 2;
  size_t n = 0;
  while (n < cap && n < sizeof (un->sun_path) && un->sun_path[n])
    n++;
  if (n == 0 || n >= cap || n >= sizeof (un->sun_path))
    return;
  if (g_sysroot_len == 0
      || sg_strncmp (un->sun_path, g_sysroot, g_sysroot_len) != 0)
    return;
  if (un->sun_path[g_sysroot_len] != '/'
      && un->sun_path[g_sysroot_len] != '\0')
    return;
  size_t rest = sg_strlen (un->sun_path + g_sysroot_len);
  if (rest == 0)
    {
      un->sun_path[0] = '/';
      un->sun_path[1] = '\0';
      rest = 1;
    }
  else
    {
      for (size_t i = 0; i < rest; i++)
        un->sun_path[i] = un->sun_path[g_sysroot_len + i];
      un->sun_path[rest] = '\0';
    }
  *addrlen = (uint32_t)(2 + rest + 1);
}
#endif

/* Local existence probe: sg_host_exists lives inside the !IS_IN(rtld) block,
   but the newer stat/link paths below are also compiled for rtld. */
static int
sg_link_dst_exists (const char *host)
{
  struct stat st;
  return RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)host, (long)&st,
                   AT_SYMLINK_NOFOLLOW) == 0;
}

/* OHOS_PATCHED: the app sandbox denies link(2)/linkat(2) with EPERM on every
   filesystem, so the gate has to fall back to a byte copy.  POSIX lock
   protocols only observe st_nlink -- shadow's do_lock_file() links its PID
   file to /etc/passwd.lock and then requires nlink == 2 -- so remember the
   emulated pair in-process and fold it into the stat return paths.  The table
   is intentionally tiny: maintainer scripts create a handful of links and
   unlink them again within the same process, and a full table just evicts the
   oldest slot.  A link whose destination is gone stops counting. */
#define SG_MAX_FAKE_LINKS 16
struct sg_fake_link {
  dev_t dev;
  ino_t ino;
  char dst[PATH_MAX];
};
static struct sg_fake_link sg_fake_links[SG_MAX_FAKE_LINKS];
static unsigned sg_fake_link_next;
static volatile int sg_fake_link_lock;

static inline void
sg_fake_link_spin_lock (void)
{
  while (__atomic_exchange_n (&sg_fake_link_lock, 1, __ATOMIC_ACQUIRE) != 0)
    {
      (void)RAW_SVC0 (__NR_sched_yield);
    }
}

static inline void
sg_fake_link_spin_unlock (void)
{
  __atomic_store_n (&sg_fake_link_lock, 0, __ATOMIC_RELEASE);
}

/* Record DST as an emulated hard link of SRC: the copy fallback preserves no
   inode, so the kernel identity of SRC is the key for both names. */
static void
sg_fake_link_record (const char *src, const char *dst)
{
  struct stat st;
  if (RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)src, (long)&st, 0) != 0)
    return;
  sg_fake_link_spin_lock ();
  struct sg_fake_link *slot = NULL;
  for (unsigned i = 0; i < SG_MAX_FAKE_LINKS; i++)
    if (sg_fake_links[i].dev == 0 && sg_fake_links[i].ino == 0)
      {
        slot = &sg_fake_links[i];
        break;
      }
  if (!slot)
    {
      slot = &sg_fake_links[sg_fake_link_next];
      sg_fake_link_next = (sg_fake_link_next + 1) % SG_MAX_FAKE_LINKS;
    }
  slot->dev = st.st_dev;
  slot->ino = st.st_ino;
  sg_copy_str (slot->dst, sizeof (slot->dst), dst);
  sg_fake_link_spin_unlock ();
}

/* Fold an emulated link into STAT when its identity matches and the emulated
   destination still exists; drop the slot once the destination is gone. */
static void
sg_fake_link_fix (struct stat *st)
{
  if (!st || st->st_nlink >= 2)
    return;
  for (unsigned i = 0; i < SG_MAX_FAKE_LINKS; i++)
    {
      char dst_copy[PATH_MAX];
      dev_t dev;
      ino_t ino;
      sg_fake_link_spin_lock ();
      dev = sg_fake_links[i].dev;
      ino = sg_fake_links[i].ino;
      if ((dev == 0 && ino == 0) || dev != st->st_dev || ino != st->st_ino ||
          sg_fake_links[i].dst[0] == '\0')
        {
          sg_fake_link_spin_unlock ();
          continue;
        }
      sg_copy_str (dst_copy, sizeof (dst_copy), sg_fake_links[i].dst);
      sg_fake_link_spin_unlock ();

      if (sg_link_dst_exists (dst_copy))
        {
          st->st_nlink = 2;
          return;
        }
      sg_fake_link_spin_lock ();
      if (sg_fake_links[i].dev == dev && sg_fake_links[i].ino == ino &&
          sg_strcmp (sg_fake_links[i].dst, dst_copy) == 0)
        {
          sg_fake_links[i].dev = 0;
          sg_fake_links[i].ino = 0;
          sg_fake_links[i].dst[0] = '\0';
        }
      sg_fake_link_spin_unlock ();
    }
}

/* The app is an unprivileged HarmonyOS process: no CAP_AUDIT_WRITE and no
   audit netlink family, so shadow's mandatory audit_open() aborts every
   account tool ("Cannot open audit interface - aborting.") and with it
   adduser/addgroup, i.e. the openssh-client postinst.  Hand back a harmless
   AF_UNIX socket instead: audit records are advisory, never an authentication
   decision, and the tools ignore a failing audit_log_user_message(). */
static long
sg_virtual_audit_socket (int type)
{
  int sv[2] = { -1, -1 };
  int sflags = SOCK_STREAM;
  if ((type & SOCK_CLOEXEC) != 0)
    sflags |= SOCK_CLOEXEC;
  long rc = RAW_SVC4 (__NR_socketpair, AF_UNIX, sflags, 0, (long)sv);
  if (rc != 0)
    return rc;
  RAW_SVC1 (__NR_close, sv[1]);
  return sv[0];
}

/* Does (DEV, INO) name the source half of a live emulated link? */
static int
sg_fake_link_ino (dev_t dev, uint64_t ino)
{
  for (unsigned i = 0; i < SG_MAX_FAKE_LINKS; i++)
    {
      char dst_copy[PATH_MAX];
      sg_fake_link_spin_lock ();
      if (sg_fake_links[i].dev != dev ||
          sg_fake_links[i].ino != (ino_t)ino ||
          sg_fake_links[i].dst[0] == '\0')
        {
          sg_fake_link_spin_unlock ();
          continue;
        }
      sg_copy_str (dst_copy, sizeof (dst_copy), sg_fake_links[i].dst);
      sg_fake_link_spin_unlock ();

      if (sg_link_dst_exists (dst_copy))
        return 1;

      sg_fake_link_spin_lock ();
      if (sg_fake_links[i].dev == dev &&
          sg_fake_links[i].ino == (ino_t)ino &&
          sg_strcmp (sg_fake_links[i].dst, dst_copy) == 0)
        {
          sg_fake_links[i].dev = 0;
          sg_fake_links[i].ino = 0;
          sg_fake_links[i].dst[0] = '\0';
        }
      sg_fake_link_spin_unlock ();
    }
  return 0;
}

/* Retire the slot whose emulated destination was just unlinked. */
static void
sg_fake_link_forget (const char *dst)
{
  sg_fake_link_spin_lock ();
  for (unsigned i = 0; i < SG_MAX_FAKE_LINKS; i++)
    {
      if (sg_fake_links[i].dst[0] == '\0')
        continue;
      if (sg_strcmp (sg_fake_links[i].dst, dst) == 0)
        {
          sg_fake_links[i].dev = 0;
          sg_fake_links[i].ino = 0;
          sg_fake_links[i].dst[0] = '\0';
        }
    }
  sg_fake_link_spin_unlock ();
}

/* Remember the invoked spelling and, for the shim, report it so a shebang
   script keeps its own name instead of the resolved symlink target. */
#if !IS_IN (rtld)
static void
sg_report_exec_name (const char *guest_path)
{
  if (__atomic_load_n (&g_hooks_set, __ATOMIC_ACQUIRE) && g_hooks.exec_name_hook
      && guest_path)
    g_hooks.exec_name_hook (guest_path);
  sg_note_exec_guest_path (guest_path);
}
static void
sg_build_vuid_env_str (char *buf, size_t cap)
{
  size_t p = 0;
  const char *pfx = "STARSHELL_VUID=";
  while (*pfx && p + 1 < cap) buf[p++] = *pfx++;
  p += sg_fmt_u32 (buf + p, cap - p - 1, g_v_ruid);
  if (p + 1 < cap) buf[p++] = ':';
  p += sg_fmt_u32 (buf + p, cap - p - 1, g_v_euid);
  if (p + 1 < cap) buf[p++] = ':';
  p += sg_fmt_u32 (buf + p, cap - p - 1, g_v_suid);
  if (p + 1 < cap) buf[p++] = ':';
  p += sg_fmt_u32 (buf + p, cap - p - 1, g_v_rgid);
  if (p + 1 < cap) buf[p++] = ':';
  p += sg_fmt_u32 (buf + p, cap - p - 1, g_v_egid);
  if (p + 1 < cap) buf[p++] = ':';
  p += sg_fmt_u32 (buf + p, cap - p - 1, g_v_sgid);
  buf[p] = '\0';
}

static long
sg_execve_with_vuid (const char *exec_path, char *const argv[], char *const envp[])
{
  if (!sg_is_fake_root () ||
      (!g_v_ruid && !g_v_euid && !g_v_suid && !g_v_rgid && !g_v_egid && !g_v_sgid &&
       !sg_find_env ("STARSHELL_VUID=", 15)))
    return g_hooks.execve_hook (exec_path, argv, envp);

  char vuid_kv[128];
  sg_build_vuid_env_str (vuid_kv, sizeof (vuid_kv));
  int env_count = 0;
  if (envp)
    while (envp[env_count])
      env_count++;

  char *stack_env[256];
  char **new_env = stack_env;
  size_t mmap_bytes = 0;
  if (env_count + 2 > 256)
    {
      mmap_bytes = ((size_t)(env_count + 2) * sizeof (char *) + 4095u) & ~(size_t)4095u;
      long mem = RAW_SVC6 (__NR_mmap, 0, (long)mmap_bytes,
                           PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if ((unsigned long)mem >= (unsigned long)-4095L)
        return mem;
      new_env = (char **)mem;
    }

  int out_i = 0;
  int replaced = 0;
  for (int i = 0; i < env_count; i++)
    {
      if (sg_strncmp (envp[i], "STARSHELL_VUID=", 15) == 0)
        {
          if (!replaced)
            {
              new_env[out_i++] = vuid_kv;
              replaced = 1;
            }
          continue;
        }
      new_env[out_i++] = envp[i];
    }
  if (!replaced)
    new_env[out_i++] = vuid_kv;
  new_env[out_i] = NULL;
  long rc = g_hooks.execve_hook (exec_path, argv, new_env);
  if (mmap_bytes)
    (void)RAW_SVC2 (__NR_munmap, (long)new_env, (long)mmap_bytes);
  return rc;
}
#endif


typedef long (*starshell_svc_dispatch_fn) (long nr, long a0, long a1, long a2,
                                           long a3, long a4, long a5);

/* Indirect dispatch slot for HSL1 (default impl) vs HSL2 (UML RPC). */
starshell_svc_dispatch_fn g_svc_dispatch = NULL;

static long
__starshell_syscall_gate_impl (long nr, long a0, long a1, long a2, long a3, long a4, long a5)
{
  sg_refresh_env ();

  switch (nr)
    {
    case __NR_io_uring_setup:
    case __NR_io_uring_enter:
    case __NR_io_uring_register:
    case __NR_clone3:
    case __NR_rseq:
      return -ENOSYS;

    case __NR_getuid:
      if (sg_is_fake_root ())
        return (long)g_v_ruid;
      break;

    case __NR_geteuid:
      if (sg_is_fake_root ())
        return (long)g_v_euid;
      break;

    case __NR_getgid:
      if (sg_is_fake_root ())
        return (long)g_v_rgid;
      break;

    case __NR_getegid:
      if (sg_is_fake_root ())
        return (long)g_v_egid;
      break;

    case __NR_setfsuid:
      if (sg_is_fake_root ())
        {
          uint32_t prev = g_v_fsuid;
          if ((uint32_t)a0 != (uint32_t)-1)
            g_v_fsuid = (uint32_t)a0;
          return (long)prev;
        }
      break;

    case __NR_setfsgid:
      if (sg_is_fake_root ())
        {
          uint32_t prev = g_v_fsgid;
          if ((uint32_t)a0 != (uint32_t)-1)
            g_v_fsgid = (uint32_t)a0;
          return (long)prev;
        }
      break;

    case __NR_setuid:
      if (sg_is_fake_root ())
        {
          uint32_t u = (uint32_t)a0;
          g_v_ruid = u;
          g_v_euid = u;
          g_v_suid = u;
          g_v_fsuid = u;
          return 0;
        }
      break;

    case __NR_setgid:
      if (sg_is_fake_root ())
        {
          uint32_t g = (uint32_t)a0;
          g_v_rgid = g;
          g_v_egid = g;
          g_v_sgid = g;
          g_v_fsgid = g;
          return 0;
        }
      break;

    case __NR_setreuid:
      if (sg_is_fake_root ())
        {
          if ((uint32_t)a0 != (uint32_t)-1)
            g_v_ruid = (uint32_t)a0;
          if ((uint32_t)a1 != (uint32_t)-1)
            {
              g_v_euid = (uint32_t)a1;
              g_v_fsuid = (uint32_t)a1;
            }
          return 0;
        }
      break;

    case __NR_setregid:
      if (sg_is_fake_root ())
        {
          if ((uint32_t)a0 != (uint32_t)-1)
            g_v_rgid = (uint32_t)a0;
          if ((uint32_t)a1 != (uint32_t)-1)
            {
              g_v_egid = (uint32_t)a1;
              g_v_fsgid = (uint32_t)a1;
            }
          return 0;
        }
      break;

    case __NR_setresuid:
      if (sg_is_fake_root ())
        {
          if ((uint32_t)a0 != (uint32_t)-1)
            g_v_ruid = (uint32_t)a0;
          if ((uint32_t)a1 != (uint32_t)-1)
            {
              g_v_euid = (uint32_t)a1;
              g_v_fsuid = (uint32_t)a1;
            }
          if ((uint32_t)a2 != (uint32_t)-1)
            g_v_suid = (uint32_t)a2;
          return 0;
        }
      break;

    case __NR_setresgid:
      if (sg_is_fake_root ())
        {
          if ((uint32_t)a0 != (uint32_t)-1)
            g_v_rgid = (uint32_t)a0;
          if ((uint32_t)a1 != (uint32_t)-1)
            {
              g_v_egid = (uint32_t)a1;
              g_v_fsgid = (uint32_t)a1;
            }
          if ((uint32_t)a2 != (uint32_t)-1)
            g_v_sgid = (uint32_t)a2;
          return 0;
        }
      break;

    case __NR_setgroups:
      if (sg_is_fake_root ())
        {
          int sz = (int)a0;
          const uint32_t *list = (const uint32_t *)a1;
          if (sz < 0 || sz > 32)
            return -EINVAL;
          for (int i = 0; i < sz; i++)
            g_v_groups[i] = list ? list[i] : 0;
          g_v_ngroups = sz;
          return 0;
        }
      break;

    case __NR_fchown:
      if (sg_is_fake_root ())
        return 0;
      break;

    case __NR_fchownat:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        unsigned int flags = (unsigned int)a4;
        /* A NULL/empty path is the AT_EMPTY_PATH fd form: no guest path to
           map, the descriptor is already a host descriptor. */
        if (!pathname || !*pathname)
          break;
        int follow = (flags & AT_SYMLINK_NOFOLLOW) ? 0 : 1;
        char host[PATH_MAX];
        int rrc = sg_resolve_path (dirfd, pathname, follow, host, sizeof (host));
        if (rrc != 0)
          return rrc;
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        if (!follow && sg_host_is_sidecar (host))
          return sg_is_fake_root () ? 0 : -EPERM;
        if (sg_is_fake_root ())
          return 0;
        return RAW_SVC5 (__NR_fchownat, AT_FDCWD, (long)host, a2, a3, flags);
      }

    case __NR_getresuid:
      if (sg_is_fake_root ())
        {
          if (a0) *(uint32_t *)a0 = g_v_ruid;
          if (a1) *(uint32_t *)a1 = g_v_euid;
          if (a2) *(uint32_t *)a2 = g_v_suid;
          return 0;
        }
      break;

    case __NR_getresgid:
      if (sg_is_fake_root ())
        {
          if (a0) *(uint32_t *)a0 = g_v_rgid;
          if (a1) *(uint32_t *)a1 = g_v_egid;
          if (a2) *(uint32_t *)a2 = g_v_sgid;
          return 0;
        }
      break;

    case __NR_getgroups:
      if (sg_is_fake_root ())
        {
          int sz = (int)a0;
          uint32_t *list = (uint32_t *)a1;
          if (sz == 0)
            return g_v_ngroups;
          if (sz < g_v_ngroups)
            return -EINVAL;
          if (g_v_ngroups > 0 && !list)
            return -EFAULT;
          for (int i = 0; i < g_v_ngroups; i++)
            list[i] = g_v_groups[i];
          return g_v_ngroups;
        }
      break;

    case __NR_umask:
      {
        long prev = RAW_SVC1 (__NR_umask, (long)(mode_t)a0);
        if (prev >= 0)
          {
            g_umask_val = (mode_t)a0;
            g_umask_ready = 1;
          }
        return prev;
      }

    case __NR_mmap:
      return sg_gate_mmap ((void *)a0, (size_t)a1, (int)a2, (int)a3, (int)a4, (off_t)a5);

    case __NR_mprotect:
      return sg_gate_mprotect ((void *)a0, (size_t)a1, (int)a2);

    case __NR_openat:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        int flags = (int)a2;
        mode_t mode = (mode_t)a3;
        if ((flags & O_CREAT) != 0)
          mode &= ~sg_effective_umask ();
#if !IS_IN (rtld)
        if (__atomic_load_n (&g_hooks_set, __ATOMIC_ACQUIRE) && g_hooks.tty_open_hook &&
            sg_is_dev_pty_path (pathname))
          {
            int handled = 0;
            long trc = g_hooks.tty_open_hook (pathname, flags, mode, &handled);
            if (handled)
              return trc;
          }
#endif
        char host[PATH_MAX];
        if (sg_try_glibc_redirect (pathname, host, sizeof (host)))
          return RAW_SVC4 (__NR_openat, AT_FDCWD, (long)host, flags, mode);
        if ((flags & O_NOFOLLOW) && !(flags & O_PATH))
          {
            char nofollow[PATH_MAX];
            if (sg_resolve_path (dirfd, pathname, 0, nofollow, sizeof (nofollow)) == 0)
              {
                char dummy[PATH_MAX];
                if (sg_read_sidecar_host (nofollow, dummy, sizeof (dummy)) == 0)
                  return -ELOOP;
              }
          }
        int rrc = sg_resolve_path (dirfd, pathname, 1, host, sizeof (host));
        if (rrc != 0)
          return rrc;
        if ((flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0 &&
            sg_bind_host_is_ro (host))
          return -EROFS;
        return RAW_SVC4 (__NR_openat, AT_FDCWD, (long)host, flags, mode);
      }

    case __NR_openat2:
      {
        /* HarmonyOS seals the raw openat2(2) syscall (SIGSYS).  GNU tar and
           other guests use it for plain opens; translate it to openat after
           the gate resolved the guest path.  RESOLVE_* restrictions stay
           permissive by design, but a failure must never fall through to the
           sealed syscall. */
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        const struct sg_open_how *uhow = (const struct sg_open_how *)a2;
        struct sg_open_how how;
        unsigned long how_size = (unsigned long)a3;
        int rc;
        /* Check the user pointers before copying: a NULL open_how is EFAULT,
           not a fault inside the gate. */
        if (!uhow)
          return -EFAULT;
        if (!pathname)
          return -EFAULT;
        if (how_size < sizeof (how))
          return -EINVAL;
        sg_memcpy (&how, (const void *)uhow, sizeof (how));
        if ((how.flags & O_CREAT) != 0)
          how.mode &= ~(uint64_t)sg_effective_umask ();
        if ((how.flags & O_NOFOLLOW) && !(how.flags & O_PATH))
          {
            char nofollow[PATH_MAX];
            if (sg_resolve_path (dirfd, pathname, 0, nofollow,
                                 sizeof (nofollow)) == 0
                && sg_host_is_sidecar (nofollow))
              return -ELOOP;
          }
        int follow = (how.flags & O_NOFOLLOW) != 0 ? 0 : 1;
        char host[PATH_MAX];
        rc = sg_resolve_path (dirfd, pathname, follow, host, sizeof (host));
        if (rc != 0)
          return rc;
        if ((how.flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0 &&
            sg_bind_host_is_ro (host))
          return -EROFS;
        return RAW_SVC4 (__NR_openat, AT_FDCWD, (long)host,
                         (long)(int)how.flags, (long)how.mode);
      }

    case __NR_newfstatat:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        struct stat *st = (struct stat *)a2;
        int flags = (int)a3;
        if (!(flags & AT_EMPTY_PATH) && pathname && *pathname)
          {
            if (sg_is_dev_pty_path (pathname))
              {
                sg_memset (st, 0, sizeof (*st));
                st->st_mode = S_IFCHR | 0666;
                st->st_nlink = 1;
                return 0;
              }
            char host[PATH_MAX];
            if (sg_try_glibc_redirect (pathname, host, sizeof (host)))
              {
                long rc = RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)host, (long)st, flags);
                if (rc == 0)
                  {
                    sg_fake_link_fix (st);
                    sg_fake_stat_owner (st);
                  }
                return rc;
              }
            int follow = !(flags & AT_SYMLINK_NOFOLLOW);
            int rrc = sg_resolve_path (dirfd, pathname, follow, host, sizeof (host));
            if (rrc != 0)
              return rrc;
            if (!follow)
              {
                char target[PATH_MAX];
                if (sg_read_sidecar_host (host, target, sizeof (target)) == 0)
                  {
                    sg_memset (st, 0, sizeof (*st));
                    st->st_mode = S_IFLNK | 0777;
                    st->st_size = (off_t)sg_strlen (target);
                    st->st_nlink = 1;
                    st->st_dev = 1;
                    st->st_ino = sg_sidecar_ino (host);
                    return 0;
                  }
              }
            {
              long rc = RAW_SVC4 (__NR_newfstatat, AT_FDCWD, (long)host, (long)st, flags);
              if (rc == 0)
                {
                  sg_fake_link_fix (st);
                  sg_fake_stat_owner (st);
                }
              return rc;
            }
          }
        long rc = RAW_SVC4 (__NR_newfstatat, dirfd, (long)pathname, (long)st, flags);
        if (rc == 0)
          {
            sg_fake_link_fix (st);
            sg_fake_stat_owner (st);
          }
        return rc;
      }

    case __NR_fstat:
      {
        long rc = RAW_SVC2 (__NR_fstat, a0, a1);
        if (rc == 0)
          {
            sg_fake_link_fix ((struct stat *)a1);
            sg_fake_stat_owner ((struct stat *)a1);
          }
        return rc;
      }

    case __NR_statx:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        int flags = (int)a2;
        unsigned int mask = (unsigned int)a3;
        struct sg_statx *sx = (struct sg_statx *)a4;
        char host[PATH_MAX];
        int use_cwd = 0;
        if (!(flags & AT_EMPTY_PATH) && pathname && *pathname)
          {
            if (sg_is_dev_pty_path (pathname) && sx)
              {
                sg_memset (sx, 0, sizeof (*sx));
                sx->stx_mask = 0x7ff;
                sx->stx_mode = S_IFCHR | 0666;
                sx->stx_nlink = 1;
                return 0;
              }
            if (sg_try_glibc_redirect (pathname, host, sizeof (host)))
              {
                use_cwd = 1;
              }
            else
              {
                int follow = !(flags & AT_SYMLINK_NOFOLLOW);
                int rrc = sg_resolve_path (dirfd, pathname, follow, host,
                                           sizeof (host));
                if (rrc != 0)
                  return rrc;
                if (!follow)
                  {
                    char target[PATH_MAX];
                    if (sg_read_sidecar_host (host, target, sizeof (target)) == 0 && sx)
                      {
                        sg_memset (sx, 0, sizeof (*sx));
                        sx->stx_mask = 0x7ff;
                        sx->stx_mode = S_IFLNK | 0777;
                        sx->stx_size = (uint64_t)sg_strlen (target);
                        sx->stx_nlink = 1;
                        sx->stx_ino = sg_sidecar_ino (host);
                        return 0;
                      }
                  }
                use_cwd = 1;
              }
          }
        int cdir = use_cwd ? AT_FDCWD : dirfd;
        const char *cpath = use_cwd ? host : pathname;
        long rc = RAW_SVC5 (__NR_statx, cdir, (long)cpath, flags, mask, (long)sx);
        if (rc == 0)
          {
            if (sx && sg_is_fake_root ())
              {
                sx->stx_uid = 0;
                sx->stx_gid = 0;
              }
            if (sx && sx->stx_nlink < 2)
              {
                dev_t sx_dev = (dev_t)(
                    (((uint64_t)sx->stx_dev_major & 0xfffff000ULL) << 32) |
                    (((uint64_t)sx->stx_dev_major & 0xfffULL) << 8) |
                    (((uint64_t)sx->stx_dev_minor & 0xffffff00ULL) << 12) |
                    ((uint64_t)sx->stx_dev_minor & 0xffULL));
                if (sg_fake_link_ino (sx_dev, (uint64_t)sx->stx_ino))
                  sx->stx_nlink = 2;
              }
            return 0;
          }
        if (rc != -ENOSYS)
          return rc;
        struct stat st;
        int fflags = (flags & AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0;
        if (flags & AT_EMPTY_PATH)
          fflags |= AT_EMPTY_PATH;
        rc = RAW_SVC4 (__NR_newfstatat, cdir, (long)cpath, (long)&st, fflags);
        if (rc < 0)
          return rc;
        sg_fake_link_fix (&st);
        sg_memset (sx, 0, sizeof (*sx));
        sx->stx_mask = 0x7ff;
        sx->stx_blksize = (uint32_t)st.st_blksize;
        sx->stx_nlink = (uint32_t)st.st_nlink;
        sx->stx_uid = sg_is_fake_root () ? 0 : st.st_uid;
        sx->stx_gid = sg_is_fake_root () ? 0 : st.st_gid;
        sx->stx_mode = (uint16_t)st.st_mode;
        sx->stx_ino = st.st_ino;
        sx->stx_size = (uint64_t)st.st_size;
        sx->stx_blocks = (uint64_t)st.st_blocks;
        sx->stx_atime.tv_sec = st.st_atim.tv_sec;
        sx->stx_atime.tv_nsec = (uint32_t)st.st_atim.tv_nsec;
        sx->stx_mtime.tv_sec = st.st_mtim.tv_sec;
        sx->stx_mtime.tv_nsec = (uint32_t)st.st_mtim.tv_nsec;
        sx->stx_ctime.tv_sec = st.st_ctim.tv_sec;
        sx->stx_ctime.tv_nsec = (uint32_t)st.st_ctim.tv_nsec;
        return 0;
      }

    case __NR_faccessat:
    case __NR_faccessat2:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        int mode = (int)a2;
        int flags = (nr == __NR_faccessat2) ? (int)a3 : 0;
        if (sg_is_dev_pty_path (pathname))
          return 0;
        char host[PATH_MAX];
        if (sg_try_glibc_redirect (pathname, host, sizeof (host)))
          return (nr == __NR_faccessat2)
                     ? RAW_SVC4 (__NR_faccessat2, AT_FDCWD, (long)host, mode, flags)
                     : RAW_SVC3 (__NR_faccessat, AT_FDCWD, (long)host, mode);
        int follow = !(flags & AT_SYMLINK_NOFOLLOW);
        int rrc = sg_resolve_path (dirfd, pathname, follow, host, sizeof (host));
        if (rrc != 0)
          return rrc;
        if ((mode & W_OK) != 0 && sg_bind_host_is_ro (host))
          return -EROFS;
        if (!follow && sg_host_is_sidecar (host))
          {
            /* A sidecar is a virtual symlink with the usual 0777 mode;
               never check access on the host file that stores it. */
            if (mode & ~(R_OK | W_OK | X_OK))
              return -EINVAL;
            return 0;
          }
        return (nr == __NR_faccessat2)
                   ? RAW_SVC4 (__NR_faccessat2, AT_FDCWD, (long)host, mode, flags)
                   : RAW_SVC3 (__NR_faccessat, AT_FDCWD, (long)host, mode);
      }

    case __NR_readlinkat:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        char *buf = (char *)a2;
        size_t bufsiz = (size_t)a3;
        char self_buf[PATH_MAX];
        if (sg_check_proc_self_exe (pathname, self_buf, sizeof (self_buf)))
          {
            size_t slen = sg_strlen (self_buf);
            size_t copy = slen < bufsiz ? slen : bufsiz;
            sg_memcpy (buf, self_buf, copy);
            return (long)copy;
          }
        char host[PATH_MAX];
        int rrc = sg_resolve_path (dirfd, pathname, 0, host, sizeof (host));
        if (rrc != 0)
          return rrc;
        char target[PATH_MAX];
        if (sg_read_sidecar_host (host, target, sizeof (target)) == 0)
          {
            size_t tlen = sg_strlen (target);
            size_t copy = tlen < bufsiz ? tlen : bufsiz;
            sg_memcpy (buf, target, copy);
            return (long)copy;
          }
        {
          long n = RAW_SVC4 (__NR_readlinkat, AT_FDCWD, (long)host, (long)buf,
                             (long)bufsiz);
          if (n > 0 && (size_t)n < bufsiz)
            {
              char tmp[PATH_MAX];
              size_t c = (size_t)n < sizeof (tmp) - 1 ? (size_t)n : sizeof (tmp) - 1;
              sg_memcpy (tmp, buf, c);
              tmp[c] = '\0';
              sg_strip_sysroot (tmp);
              size_t nlen = sg_strlen (tmp);
              size_t copy = nlen < bufsiz ? nlen : bufsiz;
              sg_memcpy (buf, tmp, copy);
              return (long)copy;
            }
          return n;
        }
        break;
      }

    case __NR_getcwd:
      {
        char *buf = (char *)a0;
        size_t size = (size_t)a1;
        long rc = RAW_SVC2 (__NR_getcwd, (long)buf, (long)size);
        if (rc > 0 && buf)
          {
            sg_strip_sysroot (buf);
            return (long)(sg_strlen (buf) + 1);
          }
        return rc;
      }

    case __NR_chdir:
      {
        char host[PATH_MAX];
        int rc = sg_resolve_path (AT_FDCWD, (const char *)a0, 1, host, sizeof (host));
        if (rc != 0)
          return rc;
        return RAW_SVC1 (__NR_chdir, (long)host);
      }

    case __NR_statfs:
      {
        char host[PATH_MAX];
        int rc = sg_resolve_path (AT_FDCWD, (const char *)a0, 1, host, sizeof (host));
        if (rc != 0)
          return rc;
        return RAW_SVC2 (__NR_statfs, (long)host, a1);
      }

    /* Filesystem-namespace changes are refused instead of forwarded with a
       guest path: the sandbox never lets them succeed and a raw forward would
       expose the host layout.  Legacy privileged calls report EPERM (what an
       unprivileged guest expects); the modern mount API and the handle-based
       interfaces cannot be emulated and report ENOSYS. */
    case __NR_mount:
    case __NR_umount2:
    case __NR_pivot_root:
    case __NR_chroot:
    case __NR_swapon:
    case __NR_swapoff:
    case __NR_acct:
    case __NR_quotactl:
      return -EPERM;

    case __NR_lookup_dcookie:
      /* Its result buffer carries a kernel path string. */
      return -ENOSYS;

    case __NR_name_to_handle_at:
    case __NR_open_by_handle_at:
    case __NR_open_tree:
    case __NR_open_tree_attr:
    case __NR_move_mount:
    case __NR_fsopen:
    case __NR_fsconfig:
    case __NR_fsmount:
    case __NR_fspick:
    case __NR_mount_setattr:
    case __NR_statmount:
    case __NR_listmount:
    case __NR_quotactl_fd:
    case __NR_fchroot:
    case __NR_setxattrat:
    case __NR_getxattrat:
    case __NR_listxattrat:
    case __NR_removexattrat:
    case __NR_file_getattr:
    case __NR_file_setattr:
      return -ENOSYS;

    case __NR_fanotify_mark:
      /* HarmonyOS seccomp seals fanotify_mark(2) with SIGSYS. */
      return -ENOSYS;

    case __NR_setxattr:
    case __NR_lsetxattr:
    case __NR_getxattr:
    case __NR_lgetxattr:
    case __NR_listxattr:
    case __NR_llistxattr:
    case __NR_removexattr:
    case __NR_lremovexattr:
      {
        int follow = (nr == __NR_setxattr || nr == __NR_getxattr
                      || nr == __NR_listxattr || nr == __NR_removexattr);
        const char *pathname = (const char *)a0;
        char host[PATH_MAX];
        if (!pathname)
          break;
        {
          int rrc = sg_resolve_path (AT_FDCWD, pathname, follow, host,
                                     sizeof (host));
          if (rrc != 0)
            return rrc;
        }
        if ((nr == __NR_setxattr || nr == __NR_lsetxattr ||
             nr == __NR_removexattr || nr == __NR_lremovexattr) &&
            sg_bind_host_is_ro (host))
          return -EROFS;
        if (!follow && sg_host_is_sidecar (host))
          {
            /* A sidecar stands for a virtual symlink, never for the host
               file that stores it. */
            switch (nr)
              {
              case __NR_setxattr:
              case __NR_lsetxattr:
                return -EPERM;
              case __NR_listxattr:
              case __NR_llistxattr:
                return 0;
              default:
                return -ENODATA;
              }
          }
        switch (nr)
          {
          case __NR_listxattr:
          case __NR_llistxattr:
            return RAW_SVC3 (nr, (long)host, a1, a2);
          case __NR_removexattr:
          case __NR_lremovexattr:
            return RAW_SVC2 (nr, (long)host, a1);
          case __NR_getxattr:
          case __NR_lgetxattr:
            return RAW_SVC4 (nr, (long)host, a1, a2, a3);
          default:
            return RAW_SVC5 (nr, (long)host, a1, a2, a3, a4);
          }
        break;
      }

    case __NR_close_range:
      {
        /* HarmonyOS rejects the raw close_range(2) syscall.  Emulate it in the
           gate so static callers (CPython subprocess close_fds, libc closefrom)
           never reach the sealed syscall.  CLOSE_RANGE_UNSHARE is unnecessary
           for this single-address-space sandbox; CLOEXEC still needs fcntl. */
        unsigned int first = (unsigned int)a0, last = (unsigned int)a1;
        unsigned int flags = (unsigned int)a2;
        if (first > last)
          return -EINVAL;
        if ((flags & ~(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC)) != 0)
          return -EINVAL;
        long dfd = RAW_SVC4 (__NR_openat, AT_FDCWD, (long)"/proc/self/fd",
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        if (dfd < 0)
          {
            for (unsigned int fd = first; fd <= last && fd < 65536; fd++)
              {
                if ((flags & CLOSE_RANGE_CLOEXEC) != 0)
                  RAW_SVC3 (__NR_fcntl, (long)fd, F_SETFD, FD_CLOEXEC);
                else
                  sg_close_guest_fd ((long)fd);
              }
            return 0;
          }
        char dbuf[8192];
        long n;
        while ((n = RAW_SVC3 (__NR_getdents64, dfd, (long)dbuf, sizeof (dbuf))) > 0)
          {
            long pos = 0;
            while (pos + (long)SG_DIRENT64_HDR <= n)
              {
                struct sg_dirent64 *d = (struct sg_dirent64 *)(dbuf + pos);
                if (d->d_reclen < SG_DIRENT64_HDR || (long)d->d_reclen > n - pos)
                  break;
                unsigned int fd = 0;
                int digits = 1;
                for (const char *nm = d->d_name; *nm != '\0'; nm++)
                  {
                    if (*nm < '0' || *nm > '9')
                      {
                        digits = 0;
                        break;
                      }
                    fd = fd * 10U + (unsigned int)(*nm - '0');
                  }
                if (digits && fd >= first && fd <= last && (long)fd != dfd)
                  {
                    if ((flags & CLOSE_RANGE_CLOEXEC) != 0)
                      RAW_SVC3 (__NR_fcntl, (long)fd, F_SETFD, FD_CLOEXEC);
                    else
                      sg_close_guest_fd ((long)fd);
                  }
                pos += (long)d->d_reclen;
              }
          }
        RAW_SVC1 (__NR_close, dfd);
        return 0;
      }

#if !IS_IN (rtld)
    case __NR_getdents64:
      {
        /* Drain batches that were entirely filtered away (a run of sidecars),
           otherwise a 0-length result would look like EOF to readdir. */
        for (;;)
          {
            long n = RAW_SVC3 (__NR_getdents64, a0, a1, a2);
            if (n <= 0)
              return n;
            long kept = sg_filter_getdents64 ((int)a0, (char *)a1, n);
            if (kept > 0)
              return kept;
          }
      }

    case __NR_mknodat:
      {
        char host[PATH_MAX];
        mode_t mode = (mode_t)a2 & ~sg_effective_umask ();
        int rc = sg_resolve_path ((int)a0, (const char *)a1, 0, host, sizeof (host));
        if (rc != 0)
          return rc;
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        return RAW_SVC4 (__NR_mknodat, AT_FDCWD, (long)host, (long)mode, a3);
      }

    case __NR_inotify_add_watch:
      {
        uint32_t mask = (uint32_t)a2;
        int follow = (mask & IN_DONT_FOLLOW) ? 0 : 1;
        char host[PATH_MAX];
        int rc = sg_resolve_path (AT_FDCWD, (const char *)a1, follow, host,
                                  sizeof (host));
        if (rc != 0)
          return rc;
        return RAW_SVC3 (__NR_inotify_add_watch, a0, (long)host, mask);
      }

    case __NR_truncate:
      {
        char host[PATH_MAX];
        int rc = sg_resolve_path (AT_FDCWD, (const char *)a0, 1, host,
                                  sizeof (host));
        if (rc != 0)
          return rc;
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        return RAW_SVC2 (__NR_truncate, (long)host, a1);
      }

    case __NR_mkdirat:
      {
        char host[PATH_MAX];
        mode_t mode = (mode_t)a2 & ~sg_effective_umask ();
        int rc = sg_resolve_path ((int)a0, (const char *)a1, 0, host, sizeof (host));
        if (rc != 0)
          return rc;
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        return RAW_SVC3 (__NR_mkdirat, AT_FDCWD, (long)host, (long)mode);
      }

    case __NR_fchmod:
      return RAW_SVC2 (__NR_fchmod, a0, a1);

    case __NR_fchmodat:
    case __NR_fchmodat2:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        unsigned int flags = (nr == __NR_fchmodat2) ? (unsigned int)a3 : 0;
        char host[PATH_MAX];
        if (!pathname)
          {
            if (nr == __NR_fchmodat2)
              return -ENOSYS;
            break;
          }
        if (nr == __NR_fchmodat2)
          {
            if ((flags & ~((unsigned int)AT_SYMLINK_NOFOLLOW
                           | (unsigned int)AT_EMPTY_PATH)) != 0)
              return -EINVAL;
            if (!*pathname)
              {
                if (flags & AT_EMPTY_PATH)
                  return -ENOSYS;
                return -ENOENT;
              }
          }
        else if (!*pathname)
          return -ENOENT;
        int follow = (flags & AT_SYMLINK_NOFOLLOW) ? 0 : 1;
        {
          int rrc = sg_resolve_path (dirfd, pathname, follow, host, sizeof (host));
          if (rrc != 0)
            return rrc;
        }
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        /* chmod(2) follows symlinks by default; only fchmodat2 with
           AT_SYMLINK_NOFOLLOW addresses the virtual link itself. */
        if (!follow && sg_host_is_sidecar (host))
          return 0;
        if (nr == __NR_fchmodat2 && flags != 0)
          return -ENOSYS;
        return RAW_SVC3 (__NR_fchmodat, AT_FDCWD, (long)host, a2);
      }

    case __NR_utimensat:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        unsigned int flags = (unsigned int)a3;
        char host[PATH_MAX];
        /* A NULL pathname applies the times to the descriptor itself. */
        if (!pathname)
          break;
        if (!*pathname)
          return -ENOENT;
        int follow = (flags & AT_SYMLINK_NOFOLLOW) ? 0 : 1;
        int rrc = sg_resolve_path (dirfd, pathname, follow, host, sizeof (host));
        if (rrc != 0)
          return rrc;
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        if (!follow && sg_host_is_sidecar (host))
          return 0;
        return RAW_SVC4 (__NR_utimensat, AT_FDCWD, (long)host, a2, flags);
      }

    case __NR_symlinkat:
      {
        const char *target = (const char *)a0;
        int newdirfd = (int)a1;
        const char *linkpath = (const char *)a2;
        char host_link[PATH_MAX];
        int lrc = sg_resolve_path (newdirfd, linkpath, 0, host_link,
                                   sizeof (host_link));
        if (lrc != 0)
          return lrc;
        if (sg_bind_host_is_ro (host_link))
          return -EROFS;
        char dummy[PATH_MAX];
        if (sg_host_exists (host_link) || sg_read_sidecar_host (host_link, dummy, sizeof (dummy)) == 0)
          return -EEXIST;
        long rc = RAW_SVC3 (__NR_symlinkat, (long)target, AT_FDCWD, (long)host_link);
        if (rc == 0)
          return 0;
        if (rc == -EACCES || rc == -EPERM || rc == -EROFS || rc == -EOPNOTSUPP)
          return sg_write_sidecar (target, host_link);
        return rc;
      }

    case __NR_linkat:
      {
        int olddirfd = (int)a0;
        const char *oldpath = (const char *)a1;
        int newdirfd = (int)a2;
        const char *newpath = (const char *)a3;
        unsigned int flags = (unsigned int)a4;
        if ((flags & ~((unsigned int)AT_SYMLINK_FOLLOW
                       | (unsigned int)AT_EMPTY_PATH)) != 0)
          return -EINVAL;
        char dst[PATH_MAX];
        {
          int lrc = sg_resolve_path (newdirfd, newpath, 0, dst, sizeof (dst));
          if (lrc != 0)
            return lrc;
        }
        if (sg_bind_host_is_ro (dst))
          return -EROFS;
        if (!oldpath || oldpath[0] == '\0')
          {
            /* AT_EMPTY_PATH links an fd: the source is already a host-side
               descriptor, only the guest destination needs mapping. */
            if ((flags & AT_EMPTY_PATH) == 0)
              return -ENOENT;
            return RAW_SVC5 (__NR_linkat, olddirfd, (long)oldpath, AT_FDCWD,
                             (long)dst, flags);
          }
        int follow = (flags & AT_SYMLINK_FOLLOW) ? 1 : 0;
        char src[PATH_MAX];
        {
          int lrc = sg_resolve_path (olddirfd, oldpath, follow, src, sizeof (src));
          if (lrc != 0)
            return lrc;
        }
        if (!follow)
          {
            char side_target[PATH_MAX];
            if (sg_read_sidecar_host (src, side_target, sizeof (side_target)) == 0)
              return sg_write_sidecar (side_target, dst);
          }
        long rc = RAW_SVC5 (__NR_linkat, AT_FDCWD, (long)src, AT_FDCWD,
                            (long)dst, 0);
        if (rc == 0)
          return 0;
        if (rc == -EACCES || rc == -EPERM || rc == -EXDEV || rc == -EOPNOTSUPP || rc == -EMLINK)
          {
            if (sg_host_exists (dst) || sg_host_is_sidecar (dst))
              return -EEXIST;
            if (sg_copy_file_host (src, dst) == 0)
              {
                sg_fake_link_record (src, dst);
                return 0;
              }
          }
        return rc;
      }

    case __NR_unlinkat:
      {
        int dirfd = (int)a0;
        const char *pathname = (const char *)a1;
        int flags = (int)a2;
        char host[PATH_MAX];
        {
          int rrc = sg_resolve_path (dirfd, pathname, 0, host, sizeof (host));
          if (rrc != 0)
            return rrc;
        }
        if (sg_bind_host_is_ro (host))
          return -EROFS;
        if (!(flags & AT_REMOVEDIR))
          {
            char side[PATH_MAX];
            size_t spos = sg_copy_str (side, sizeof (side), host);
            if (sg_append (side, sizeof (side), &spos, SG_SYM_SUFFIX, sizeof (SG_SYM_SUFFIX) - 1) == 0 &&
                RAW_SVC3 (__NR_unlinkat, AT_FDCWD, (long)side, 0) == 0)
              {
                RAW_SVC3 (__NR_unlinkat, AT_FDCWD, (long)host, 0);
                sg_fake_link_forget (host);
                return 0;
              }
          }
        {
          long rc = RAW_SVC3 (__NR_unlinkat, AT_FDCWD, (long)host, flags);
          if (rc == 0)
            sg_fake_link_forget (host);
          return rc;
        }
      }

    case __NR_renameat:
    case __NR_renameat2:
      {
        int olddirfd = (int)a0;
        const char *oldpath = (const char *)a1;
        int newdirfd = (int)a2;
        const char *newpath = (const char *)a3;
        unsigned int flags = (nr == __NR_renameat2) ? (unsigned int)a4 : 0;
        if (flags != 0 && flags != RENAME_NOREPLACE && flags != RENAME_EXCHANGE)
          return -EINVAL;
        char old_host[PATH_MAX], new_host[PATH_MAX];
        {
          int rrc = sg_resolve_path (olddirfd, oldpath, 0, old_host,
                                     sizeof (old_host));
          if (rrc == 0)
            rrc = sg_resolve_path (newdirfd, newpath, 0, new_host,
                                   sizeof (new_host));
          if (rrc != 0)
            return rrc;
        }
        if (sg_bind_host_is_ro (old_host) || sg_bind_host_is_ro (new_host))
          return -EROFS;
        char old_sc[PATH_MAX], new_sc[PATH_MAX];
        size_t opos = sg_copy_str (old_sc, sizeof (old_sc), old_host);
        size_t npos = sg_copy_str (new_sc, sizeof (new_sc), new_host);
        int can_sc = (sg_append (old_sc, sizeof (old_sc), &opos, SG_SYM_SUFFIX, sizeof (SG_SYM_SUFFIX) - 1) == 0 &&
                      sg_append (new_sc, sizeof (new_sc), &npos, SG_SYM_SUFFIX, sizeof (SG_SYM_SUFFIX) - 1) == 0);
        int old_side = can_sc && sg_host_exists (old_sc);
        int new_side = can_sc && sg_host_exists (new_sc);
        int old_real = sg_host_exists (old_host);
        int new_real = sg_host_exists (new_host);
        if (flags == RENAME_EXCHANGE)
          {
            if ((!old_side && !old_real) || (!new_side && !new_real))
              return -ENOENT;
            if (old_side && new_side)
              return RAW_SVC5 (__NR_renameat2, AT_FDCWD, (long)old_sc,
                               AT_FDCWD, (long)new_sc, RENAME_EXCHANGE);
            if (!old_side && !new_side)
              return RAW_SVC5 (__NR_renameat2, AT_FDCWD, (long)old_host,
                               AT_FDCWD, (long)new_host, RENAME_EXCHANGE);
            /* One real entry against one sidecar has no single-syscall form:
               swap both representations, then roll the real rename back if the
               sidecar rename fails. */
            const char *real_from = old_side ? new_host : old_host;
            const char *real_to = old_side ? old_host : new_host;
            const char *sc_from = old_side ? old_sc : new_sc;
            const char *sc_to = old_side ? new_sc : old_sc;
            long rc = RAW_SVC4 (__NR_renameat, AT_FDCWD, (long)real_from,
                                AT_FDCWD, (long)real_to);
            if (rc != 0)
              return rc;
            rc = RAW_SVC4 (__NR_renameat, AT_FDCWD, (long)sc_from,
                           AT_FDCWD, (long)sc_to);
            if (rc == 0)
              return 0;
            if (RAW_SVC4 (__NR_renameat, AT_FDCWD, (long)real_to,
                          AT_FDCWD, (long)real_from) != 0)
              return -EIO;
            return rc;
          }
        if (!old_side && !old_real)
          return -ENOENT;
        if (flags == RENAME_NOREPLACE && (new_side || new_real))
          return -EEXIST;
        if (old_side)
          {
            if (new_side)
              RAW_SVC3 (__NR_unlinkat, AT_FDCWD, (long)new_sc, 0);
            else if (new_real)
              {
                if (sg_host_is_dir (new_host))
                  return -EISDIR;
                RAW_SVC3 (__NR_unlinkat, AT_FDCWD, (long)new_host, 0);
              }
            return RAW_SVC4 (__NR_renameat, AT_FDCWD, (long)old_sc, AT_FDCWD, (long)new_sc);
          }
        if (new_side)
          {
            if (sg_host_is_dir (old_host))
              return -ENOTDIR;
            RAW_SVC3 (__NR_unlinkat, AT_FDCWD, (long)new_sc, 0);
          }
        return RAW_SVC4 (__NR_renameat, AT_FDCWD, (long)old_host, AT_FDCWD, (long)new_host);
      }

    case __NR_socket:
      if ((int) a0 == AF_NETLINK && (int) a2 == NETLINK_AUDIT)
        return sg_virtual_audit_socket ((int) a1);
      break;

    case __NR_bind:
    case __NR_connect:
      {
        struct sg_sockaddr_un un_out;
        uint32_t len_out = 0;
        int applied = 0;
        int rrc = sg_remap_unix_addr ((const void *)a1, (uint32_t)a2, &un_out,
                                      &len_out, &applied);
        if (rrc != 0)
          return rrc;
        if (applied)
          return RAW_SVC3 (nr, a0, (long)&un_out, (long)len_out);
        break;
      }

    case __NR_sendto:
      {
        /* sendto(fd, buf, len, flags, dest_addr, addrlen): same AF_UNIX guest
           path as connect(2), one argument later. */
        struct sg_sockaddr_un un_out;
        uint32_t len_out = 0;
        int applied = 0;
        int rrc = sg_remap_unix_addr ((const void *)a4, (uint32_t)a5, &un_out,
                                      &len_out, &applied);
        if (rrc != 0)
          return rrc;
        if (applied)
          return RAW_SVC6 (__NR_sendto, a0, a1, a2, a3, (long)&un_out,
                           (long)len_out);
        break;
      }

    case __NR_getsockname:
    case __NR_getpeername:
      {
        long rc = RAW_SVC3 (nr, a0, a1, a2);
        if (rc == 0)
          sg_strip_unix_addr ((void *)a1, (uint32_t *)a2);
        return rc;
      }

    case __NR_accept:
      {
        long rc = RAW_SVC3 (__NR_accept, a0, a1, a2);
        if (rc >= 0)
          sg_strip_unix_addr ((void *)a1, (uint32_t *)a2);
        return rc;
      }

    case __NR_accept4:
      {
        long rc = RAW_SVC4 (__NR_accept4, a0, a1, a2, a3);
        if (rc >= 0)
          sg_strip_unix_addr ((void *)a1, (uint32_t *)a2);
        return rc;
      }

    case __NR_getsockopt:
      {
        long rc = RAW_SVC5 (__NR_getsockopt, a0, a1, a2, a3, a4);
        if (rc == 0 && a1 == 1 /* SOL_SOCKET */ && a2 == 17 /* SO_PEERCRED */ &&
            a3 && a4 && *(uint32_t *)a4 >= sizeof (struct sg_ucred) && sg_is_fake_root ())
          {
            struct sg_ucred *cred = (struct sg_ucred *)a3;
            uint32_t real_uid = (uint32_t)RAW_SVC0 (__NR_getuid);
            if (cred->uid == real_uid)
              {
                cred->uid = g_v_euid;
                cred->gid = g_v_egid;
              }
          }
        return rc;
      }

    case __NR_execve:
      if (__atomic_load_n (&g_hooks_set, __ATOMIC_ACQUIRE) && g_hooks.execve_hook)
        {
          const char *pathname = (const char *)a0;
          if (!pathname)
            return -EFAULT;
          if (!*pathname)
            return -ENOENT;
          /* Resolve absolute guest paths through the same sidecar-aware walk
             as openat(2) so execve("/bin/sh") and desktop-file symlinks work
             for any staged layout.  A failed resolution must not fall back to
             the host path; passthrough namespaces keep the shim's own mapping
             (on the normalized spelling). */
          if (pathname[0] == '/')
            {
              char normalized[PATH_MAX];
              int nrc = sg_normalize_path (pathname, normalized,
                                           sizeof (normalized));
              if (nrc != 0)
                return nrc;
              if (sg_is_passthrough (normalized))
                {
                  sg_report_exec_name (normalized);
                  return sg_execve_with_vuid (normalized, (char *const *)a1,
                                              (char *const *)a2);
                }
              char host[PATH_MAX];
              int rrc = sg_resolve_path (AT_FDCWD, normalized, 1, host,
                                         sizeof (host));
              if (rrc != 0)
                return rrc;
              sg_report_exec_name (normalized);
              return sg_execve_with_vuid (host, (char *const *)a1,
                                          (char *const *)a2);
            }
          sg_report_exec_name (pathname);
          return sg_execve_with_vuid (pathname, (char *const *)a1,
                                      (char *const *)a2);
        }
      break;

    case __NR_execveat:
      if (__atomic_load_n (&g_hooks_set, __ATOMIC_ACQUIRE) && g_hooks.execve_hook)
        {
          const char *pathname = (const char *)a1;
          char host[PATH_MAX];
          /* NULL/empty pathname is the AT_EMPTY_PATH fd form: there is no
             guest path to relocate, the descriptor is already a host fd. */
          if (!pathname)
            {
              if (((int)a4 & AT_EMPTY_PATH) != 0)
                break;
              return -EFAULT;
            }
          if (!*pathname)
            {
              if (((int)a4 & AT_EMPTY_PATH) == 0)
                return -ENOENT;
              break;
            }
          int rrc = sg_resolve_path ((int)a0, pathname, 1, host, sizeof (host));
          if (rrc != 0)
            return rrc;
          sg_report_exec_name (pathname);
          return sg_execve_with_vuid (host, (char *const *)a2,
                                      (char *const *)a3);
        }
      break;

    case __NR_ioctl:
      if (__atomic_load_n (&g_hooks_set, __ATOMIC_ACQUIRE) && g_hooks.ioctl_hook)
        {
          int handled = 0;
          long rc = g_hooks.ioctl_hook ((int)a0, (unsigned long)a1, (void *)a2, &handled);
          if (handled)
            return rc;
        }
      break;

    case __NR_close:
      return sg_close_guest_fd (a0);
#endif

    /* Stage-2 seccomp SIGSYS closure: privileged/namespace/clock -> -EPERM */
    case 97:  /* unshare */
    case 112: /* clock_settime */
    case 161: /* sethostname */
    case 162: /* setdomainname */
    case 170: /* settimeofday */
    case 171: /* adjtimex */
    case 266: /* clock_adjtime */
    case 268: /* setns */
    case 272: /* kcmp */
      return -EPERM;

    /* Stage-2 seccomp SIGSYS closure: P0/P1/P2 unsupported -> -ENOSYS */
    case 42:  /* nfsservctl */
    case 58:  /* vhangup */
    case 100: /* get_robust_list */
    case 104: /* kexec_load */
    case 105: /* init_module */
    case 106: /* delete_module */
    case 116: /* syslog */
    case 180: case 181: case 182: case 183: case 184: case 185: /* mq_* */
    case 186: case 187: case 188: case 189: /* msg* */
    case 190: case 191: case 192: case 193: /* sem* */
    case 194: case 195: case 196: case 197: /* shm* */
    case 217: case 218: case 219: /* add_key, request_key, keyctl */
    case 234: case 235: case 236: case 237: case 238: case 239: /* remap_file_pages / NUMA */
    case 262: /* fanotify_init */
    case 273: /* finit_module */
    case 280: /* bpf */
    case 288: case 289: case 290: /* pkey_mprotect, pkey_alloc, pkey_free */
    case 292: /* io_pgetevents */
    case 294: /* kexec_file_load */
    case 444: case 445: case 446: /* landlock_* */
    case 447: /* memfd_secret */
    case 448: /* process_mrelease */
    case 450: /* set_mempolicy_home_node */
    case 451: /* cachestat */
    case 453: /* map_shadow_stack */
    case 454: case 455: case 456: /* futex_wake, futex_wait, futex_requeue */
    case 459: case 460: case 461: /* lsm_* */
    case 462: /* mseal */
      return -ENOSYS;
    }

  /* Unallocated slots (244..259) and 32-bit time64 / compat gap (295..423) */
  if ((nr >= 244 && nr <= 259) || (nr >= 295 && nr <= 423))
    return -ENOSYS;

  return RAW_SVC6 (nr, a0, a1, a2, a3, a4, a5);
}

long
__starshell_syscall_gate (long nr, long a0, long a1, long a2, long a3, long a4, long a5)
{
  starshell_svc_dispatch_fn fn = __atomic_load_n (&g_svc_dispatch, __ATOMIC_ACQUIRE);
  if (__builtin_expect (fn != NULL, 0))
    return fn (nr, a0, a1, a2, a3, a4, a5);
  return __starshell_syscall_gate_impl (nr, a0, a1, a2, a3, a4, a5);
}
#if IS_IN (libc)
hidden_def (__starshell_syscall_gate)
#endif
