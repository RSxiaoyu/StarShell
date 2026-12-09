/* StarShell syscall gate (freestanding, zero-libc).
 *
 * Shared by pure static ELF guests (exp/static-svc-rewrite) and full
 * unpatched-glibc guests (exp/full-svc-rewrite).  Never calls malloc/printf/
 * tls/libc: all host syscalls go through inline `svc #0` (SS_CAT/RAW_SVC).
 */
#define _GNU_SOURCE
#include "static_gate.h"
#include "static_rewrite.h"
#include "elfloader.h"
#include "freestanding.h"
#include "../tty_state.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <termios.h>
#include "../vsys_core.h"

#if defined(__aarch64__)

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1UL << 22)
#endif
#ifndef __NR_mseal
#define __NR_mseal 462
#endif
#ifndef TIOCGPTN
#define TIOCGPTN 0x80045430UL
#endif
#ifndef TIOCSPTLCK
#define TIOCSPTLCK 0x40045431UL
#endif
#ifndef FIONREAD
#define FIONREAD 0x541BUL
#endif
#ifndef TIOCGWINSZ
#define TIOCGWINSZ 0x5413UL
#endif
#ifndef TIOCSWINSZ
#define TIOCSWINSZ 0x5414UL
#endif
#ifndef TIOCGPGRP
#define TIOCGPGRP 0x540FUL
#endif
#ifndef TIOCSPGRP
#define TIOCSPGRP 0x5410UL
#endif
#ifndef TIOCSCTTY
#define TIOCSCTTY 0x540EUL
#endif
#ifndef TIOCNOTTY
#define TIOCNOTTY 0x5422UL
#endif
#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC 1030
#endif
#ifndef F_DUPFD
#define F_DUPFD 0
#endif
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef NETLINK_AUDIT
#define NETLINK_AUDIT 9
#endif

#define IS_IN(x) 0
#define hidden_def(x)

__attribute__((visibility("hidden"))) char **starshell_static_environ;
#define __environ starshell_static_environ

#define SS_CAT2(a, b) a##b
#define SS_CAT(a, b) SS_CAT2(a, b)
#define INTERNAL_SYSCALL_RAW_SVC(nr, nargs, ...) SS_CAT(ss_syscall, nargs)(nr, ##__VA_ARGS__)

#define __starshell_syscall_gate starshell_static_gate_impl
#define __starshell_register_hooks starshell_static_register_hooks

#pragma GCC visibility push(hidden)
long starshell_static_gate_impl(long nr, long a0, long a1, long a2, long a3, long a4, long a5);
#include "../../../scripts/glibc-ohos/starshell_gate.c"
#pragma GCC visibility pop

extern STARSHELL_GATE_VIS long starshell_call_on_stack(
    uintptr_t new_sp, void *fn, long a0, long a1, long a2, long a3);

/* ---- full-svc-rewrite VMA table --------------------------------------- */
#define SG_MAX_VMAS      4096
#define SG_VMA_FILE      0x1u
#define SG_VMA_REWRITTEN 0x2u
#define SG_PROT_BTI      0x10

struct sg_vma {
    uintptr_t start;
    uintptr_t end;
    uint32_t  flags;
};

static struct sg_vma *g_vmas;
static volatile int g_vma_lock;
static volatile int g_mprotect_rewrite_lock;
static int g_full_svc_rewrite = -1;
static int g_gate_trace = -1;

static inline void sg_spin_lock(volatile int *lk) {
    while (__atomic_exchange_n(lk, 1, __ATOMIC_ACQUIRE) != 0) {}
}

static inline void sg_spin_unlock(volatile int *lk) {
    __atomic_store_n(lk, 0, __ATOMIC_RELEASE);
}

static int vma_ensure_init_locked(void) {
    if (g_vmas) return 0;
    long mem = RAW_SVC6(__NR_mmap, 0, (long)(SG_MAX_VMAS * sizeof(struct sg_vma)),
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss_sys_err(mem)) return -ENOMEM;
    g_vmas = (struct sg_vma *)mem;
    return 0;
}

static void vma_add_slot_locked(uintptr_t start, uintptr_t end, uint32_t flags) {
    if (end <= start || !g_vmas) return;
    for (int i = 0; i < SG_MAX_VMAS; i++) {
        if (g_vmas[i].start == 0) {
            g_vmas[i].start = start;
            g_vmas[i].end = end;
            g_vmas[i].flags = flags;
            return;
        }
    }
}

static void vma_remove_locked(uintptr_t start, uintptr_t end) {
    if (!g_vmas || end <= start) return;
    for (int i = 0; i < SG_MAX_VMAS; i++) {
        uintptr_t vs = g_vmas[i].start;
        uintptr_t ve = g_vmas[i].end;
        uint32_t vf = g_vmas[i].flags;
        if (vs == 0 || end <= vs || start >= ve) continue;
        if (start <= vs && end >= ve) {
            g_vmas[i].start = 0;
            g_vmas[i].end = 0;
            g_vmas[i].flags = 0;
        } else if (start <= vs && end > vs) {
            g_vmas[i].start = end;
        } else if (start > vs && end >= ve) {
            g_vmas[i].end = start;
        } else {
            g_vmas[i].end = start;
            vma_add_slot_locked(end, ve, vf);
        }
    }
}

static void vma_record(uintptr_t start, uintptr_t end, uint32_t flags) {
    sg_spin_lock(&g_vma_lock);
    if (vma_ensure_init_locked() == 0) {
        vma_remove_locked(start, end);
        vma_add_slot_locked(start, end, flags);
    }
    sg_spin_unlock(&g_vma_lock);
}

static void vma_unmap(uintptr_t start, uintptr_t end) {
    sg_spin_lock(&g_vma_lock);
    vma_remove_locked(start, end);
    sg_spin_unlock(&g_vma_lock);
}

static long sg_full_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    size_t len_al = (len + 4095UL) & ~4095UL;
    if (len_al == 0) {
        return RAW_SVC6(__NR_mmap, (long)addr, (long)len, prot, flags, fd, off);
    }
    int clean_prot = prot & ~SG_PROT_BTI;
    int is_file = (!(flags & MAP_ANONYMOUS) && fd >= 0);

    if (is_file && (clean_prot & PROT_EXEC)) {
        int aflags = MAP_PRIVATE | MAP_ANONYMOUS | (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE));
        long anon = RAW_SVC6(__NR_mmap, (long)addr, (long)len_al,
                             PROT_READ | PROT_WRITE, aflags, -1, 0);
        if (ss_sys_err(anon)) return anon;

        size_t done = 0;
        while (done < len) {
            long r = RAW_SVC4(__NR_pread64, fd, anon + (long)done,
                              (long)(len - done), off + (off_t)done);
            if (r == -EINTR) continue;
            if (r <= 0) break;
            done += (size_t)r;
        }

        int rrc = starshell_rewrite_range_cached(fd, off, (uintptr_t)anon, len);
        if (rrc < 0) {
            RAW_SVC2(__NR_munmap, anon, (long)len_al);
            return rrc;
        }
        RAW_SVC5(__NR_prctl, SG_PRCTL_JIT, 0, 0, 0, 0);
        long mrc = RAW_SVC3(__NR_mprotect, anon, (long)len_al, clean_prot);
        if (mrc != 0 && (clean_prot & PROT_WRITE)) {
            mrc = RAW_SVC3(__NR_mprotect, anon, (long)len_al, clean_prot & ~PROT_WRITE);
        }
        if (mrc != 0) {
            starshell_rewrite_on_munmap((uintptr_t)anon, (uintptr_t)anon + len_al);
            RAW_SVC2(__NR_munmap, anon, (long)len_al);
            return mrc;
        }
        vma_record((uintptr_t)anon, (uintptr_t)anon + len_al,
                   SG_VMA_FILE | SG_VMA_REWRITTEN);
        return anon;
    }

    if (clean_prot & PROT_EXEC) {
        RAW_SVC5(__NR_prctl, SG_PRCTL_JIT, 0, 0, 0, 0);
    }
    long rc = RAW_SVC6(__NR_mmap, (long)addr, (long)len, clean_prot, flags, fd, off);
    if (!ss_sys_err(rc)) {
        vma_record((uintptr_t)rc, (uintptr_t)rc + len_al,
                   is_file ? SG_VMA_FILE : 0u);
    }
    return rc;
}

static long sg_full_mprotect(void *addr, size_t len, int prot) {
    if ((prot & PROT_EXEC) == 0) {
        return RAW_SVC3(__NR_mprotect, (long)addr, (long)len, prot);
    }
    int clean_prot = prot & ~SG_PROT_BTI;
    uintptr_t start = (uintptr_t)addr & ~4095UL;
    uintptr_t end = ((uintptr_t)addr + len + 4095UL) & ~4095UL;

    sg_spin_lock(&g_mprotect_rewrite_lock);
    for (;;) {
        struct { uintptr_t lo; uintptr_t hi; } todo[64];
        int ntodo = 0;
        int more = 0;

        sg_spin_lock(&g_vma_lock);
        if (g_vmas) {
            for (int i = 0; i < SG_MAX_VMAS; i++) {
                if (g_vmas[i].start == 0) continue;
                if ((g_vmas[i].flags & (SG_VMA_FILE | SG_VMA_REWRITTEN)) != SG_VMA_FILE) continue;
                uintptr_t lo = g_vmas[i].start > start ? g_vmas[i].start : start;
                uintptr_t hi = g_vmas[i].end < end ? g_vmas[i].end : end;
                if (lo < hi) {
                    if (ntodo == 64) {
                        more = 1;
                        break;
                    }
                    todo[ntodo].lo = lo;
                    todo[ntodo].hi = hi;
                    ntodo++;
                }
            }
        }
        sg_spin_unlock(&g_vma_lock);

        for (int t = 0; t < ntodo; t++) {
            uintptr_t lo = todo[t].lo;
            uintptr_t hi = todo[t].hi;
            long wrc = RAW_SVC3(__NR_mprotect, (long)lo, (long)(hi - lo), PROT_READ | PROT_WRITE);
            if (wrc != 0) {
                sg_spin_unlock(&g_mprotect_rewrite_lock);
                return wrc;
            }
            int rrc = starshell_rewrite_range(lo, hi);
            if (rrc < 0) {
                sg_spin_unlock(&g_mprotect_rewrite_lock);
                return rrc;
            }
            vma_record(lo, hi, SG_VMA_FILE | SG_VMA_REWRITTEN);
        }
        if (!more) break;
    }
    sg_spin_unlock(&g_mprotect_rewrite_lock);

    RAW_SVC5(__NR_prctl, SG_PRCTL_JIT, 0, 0, 0, 0);
    long mrc = RAW_SVC3(__NR_mprotect, (long)addr, (long)len, clean_prot);
    if (mrc != 0 && (clean_prot & PROT_WRITE)) {
        mrc = RAW_SVC3(__NR_mprotect, (long)addr, (long)len, clean_prot & ~PROT_WRITE);
    }
    return mrc;
}

static long sg_full_munmap(void *addr, size_t len) {
    long rc = RAW_SVC2(__NR_munmap, (long)addr, (long)len);
    if (rc == 0 && len > 0) {
        uintptr_t start = (uintptr_t)addr & ~4095UL;
        uintptr_t end = ((uintptr_t)addr + len + 4095UL) & ~4095UL;
        sg_spin_lock(&g_mprotect_rewrite_lock);
        vma_unmap(start, end);
        starshell_rewrite_on_munmap(start, end);
        sg_spin_unlock(&g_mprotect_rewrite_lock);
    }
    return rc;
}

/* ---- freestanding SoftPTY emulation ----------------------------------- */
#define SG_MAX_TTY_FDS 256
#define SG_MAX_VPTY    32

struct sg_vpty_slot {
    int active;
    int pts_id;
    int master_fd;
    int slave_fd;
    uint64_t master_dev;
    uint64_t master_ino;
    uint64_t slave_dev;
    uint64_t slave_ino;
    struct termios term;
    struct winsize ws;
};

static volatile int g_vpty_lock;
static struct sg_vpty_slot g_vpty[SG_MAX_VPTY];
static unsigned char g_tty_fds[SG_MAX_TTY_FDS];
static int g_tty_pts_id[SG_MAX_TTY_FDS];
static int g_next_pts_id = 0;
static int g_tty_inited = 0;
static int g_has_tty_inode = 0;
static uint64_t g_tty_dev = 0;
static uint64_t g_tty_ino = 0;

static struct termios g_sg_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CS8 | CREAD | CLOCAL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN,
    .c_cc = {
        [VINTR] = STARSHELL_TTY_VINTR,
        [VQUIT] = STARSHELL_TTY_VQUIT,
        [VERASE] = STARSHELL_TTY_VERASE,
        [VKILL] = STARSHELL_TTY_VKILL,
        [VEOF] = STARSHELL_TTY_VEOF,
        [VSUSP] = STARSHELL_TTY_VSUSP,
    },
};

static unsigned long sg_parse_u64(const char *s, const char **end_out) {
    unsigned long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10UL + (unsigned long)(*s - '0');
        s++;
    }
    if (end_out) *end_out = s;
    return v;
}

static void sg_tty_fds_init_locked(void) {
    if (g_tty_inited) return;
    g_tty_inited = 1;
    const char *env = sg_find_env("STARSHELL_TTY_INODE=", 20);
    if (env && *env) {
        const char *p = NULL;
        unsigned long d = sg_parse_u64(env, &p);
        if (p && *p == ':') {
            unsigned long ino = sg_parse_u64(p + 1, &p);
            g_tty_dev = (uint64_t)d;
            g_tty_ino = (uint64_t)ino;
            g_has_tty_inode = 1;
        }
    }
    for (int fd = 0; fd <= 2; fd++) {
        struct stat st;
        if (RAW_SVC2(__NR_fstat, fd, (long)&st) == 0 && S_ISSOCK(st.st_mode)) {
            if (!g_has_tty_inode || (st.st_dev == g_tty_dev && st.st_ino == g_tty_ino)) {
                g_tty_fds[fd] = 1;
            }
        }
    }
}

static int sg_is_stdio_fd(int fd) {
    if (fd < 0) return 0;
    sg_spin_lock(&g_vpty_lock);
    sg_tty_fds_init_locked();
    if (fd < SG_MAX_TTY_FDS && g_tty_fds[fd]) {
        sg_spin_unlock(&g_vpty_lock);
        return 1;
    }
    int has_inode = g_has_tty_inode;
    uint64_t tdev = g_tty_dev;
    uint64_t tino = g_tty_ino;
    sg_spin_unlock(&g_vpty_lock);
    if (!has_inode) return 0;
    struct stat st;
    if (RAW_SVC2(__NR_fstat, fd, (long)&st) == 0 &&
        st.st_dev == tdev && st.st_ino == tino) {
        if (fd < SG_MAX_TTY_FDS) {
            sg_spin_lock(&g_vpty_lock);
            g_tty_fds[fd] = 1;
            sg_spin_unlock(&g_vpty_lock);
        }
        return 1;
    }
    return 0;
}

static int sg_pts_id_for_fd(int fd) {
    if (fd < 0) return 0;
    sg_spin_lock(&g_vpty_lock);
    if (fd < SG_MAX_TTY_FDS && g_tty_fds[fd]) {
        int cached = g_tty_pts_id[fd];
        sg_spin_unlock(&g_vpty_lock);
        return cached;
    }
    sg_spin_unlock(&g_vpty_lock);
    struct stat st;
    if (RAW_SVC2(__NR_fstat, fd, (long)&st) != 0) return 0;
    int pid = 0;
    sg_spin_lock(&g_vpty_lock);
    for (int i = 0; i < SG_MAX_VPTY; i++) {
        if (!g_vpty[i].active) continue;
        if ((st.st_dev == g_vpty[i].master_dev && st.st_ino == g_vpty[i].master_ino) ||
            (st.st_dev == g_vpty[i].slave_dev && st.st_ino == g_vpty[i].slave_ino)) {
            pid = g_vpty[i].pts_id;
            break;
        }
    }
    if (pid > 0 && fd < SG_MAX_TTY_FDS) {
        g_tty_fds[fd] = 1;
        g_tty_pts_id[fd] = pid;
    }
    sg_spin_unlock(&g_vpty_lock);
    return pid;
}

static struct sg_vpty_slot *sg_vpty_find_locked(int pts_id) {
    for (int i = 0; i < SG_MAX_VPTY; i++) {
        if (g_vpty[i].active && g_vpty[i].pts_id == pts_id) return &g_vpty[i];
    }
    return NULL;
}

static volatile struct starshell_pty_shm *g_pty_shm = NULL;
static int g_pty_shm_inited = 0;

static volatile struct starshell_pty_shm *sg_get_pty_shm(void) {
    if (__atomic_load_n(&g_pty_shm_inited, __ATOMIC_ACQUIRE)) {
        return g_pty_shm;
    }
    sg_spin_lock(&g_vpty_lock);
    if (!g_pty_shm_inited) {
        const char *env = sg_find_env("STARSHELL_PTY_SHM_FD=", 21);
        if (env && *env) {
            int fd = (int)ss_atoi(env);
            if (fd > 2) {
                long m = RAW_SVC6(__NR_mmap, 0, STARSHELL_PTY_SHM_SIZE,
                                  PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                if (!ss_sys_err(m)) {
                    volatile struct starshell_pty_shm *p =
                        (volatile struct starshell_pty_shm *)m;
                    if (vsys_pty_shm_is_valid(p)) {
                        g_pty_shm = p;
                    } else {
                        RAW_SVC2(__NR_munmap, m, STARSHELL_PTY_SHM_SIZE);
                    }
                }
            }
        }
        __atomic_store_n(&g_pty_shm_inited, 1, __ATOMIC_RELEASE);
    }
    sg_spin_unlock(&g_vpty_lock);
    return g_pty_shm;
}

static void sg_sync_tty_flags(const struct termios *t) {
    if (!t) return;
    struct starshell_tty_state st;
    ss_memset(&st, 0, sizeof(st));
    if (t->c_lflag & ICANON) st.flags |= STARSHELL_TTY_ICANON;
    if (t->c_lflag & ECHO)   st.flags |= STARSHELL_TTY_ECHO;
    if (t->c_lflag & ISIG)   st.flags |= STARSHELL_TTY_ISIG;
    if (t->c_iflag & ICRNL)  st.flags |= STARSHELL_TTY_ICRNL;
    st.cc[0] = (uint8_t)t->c_cc[VERASE];
    st.cc[1] = (uint8_t)t->c_cc[VEOF];
    st.cc[2] = (uint8_t)t->c_cc[VINTR];
    st.cc[3] = (uint8_t)t->c_cc[VQUIT];
    st.cc[4] = (uint8_t)t->c_cc[VSUSP];
    st.cc[5] = (uint8_t)t->c_cc[VKILL];
    volatile struct starshell_pty_shm *shm = sg_get_pty_shm();
    if (shm) {
        vsys_pty_shm_write_tty(shm, st.flags, st.cc);
        return;
    }
    const char *tty_file = sg_find_env("STARSHELL_TTY_FILE=", 19);
    if (!tty_file || !*tty_file) return;
    long tfd = RAW_SVC4(__NR_openat, AT_FDCWD, (long)tty_file,
                        O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (tfd >= 0) {
        (void)RAW_SVC3(__NR_write, tfd, (long)&st, (long)sizeof(st));
        RAW_SVC1(__NR_close, tfd);
    }
}

static long sg_open_dev_tty_fd(void) {
    for (int cand = 0; cand <= 2; cand++) {
        if (sg_is_stdio_fd(cand)) {
            long fd = RAW_SVC3(__NR_fcntl, cand, F_DUPFD_CLOEXEC, 0);
            if (fd >= 0 && fd < SG_MAX_TTY_FDS) {
                sg_spin_lock(&g_vpty_lock);
                g_tty_fds[fd] = 1;
                g_tty_pts_id[fd] = g_tty_pts_id[cand];
                sg_spin_unlock(&g_vpty_lock);
            }
            return fd;
        }
    }
    return -ENXIO;
}

static long sg_tty_open_hook(const char *guest_path, int flags, mode_t mode, int *handled) {
    (void)mode;
    *handled = 0;
    if (!guest_path) return -ENOENT;
    if (ss_strcmp(guest_path, "/dev/tty") == 0) {
        *handled = 1;
        return sg_open_dev_tty_fd();
    }
    if (ss_strcmp(guest_path, "/dev/ptmx") == 0) {
        *handled = 1;
        int sv[2] = {-1, -1};
        int sflags = SOCK_STREAM;
        if (flags & O_CLOEXEC) sflags |= SOCK_CLOEXEC;
        if (flags & O_NONBLOCK) sflags |= SOCK_NONBLOCK;
        long rc = ss_syscall4(SYS_socketpair, AF_UNIX, sflags, 0, (long)sv);
        if (rc < 0) return rc;

        struct stat mst, sst;
        ss_memset(&mst, 0, sizeof(mst));
        ss_memset(&sst, 0, sizeof(sst));
        (void)RAW_SVC2(__NR_fstat, sv[0], (long)&mst);
        (void)RAW_SVC2(__NR_fstat, sv[1], (long)&sst);

        int pts_id = -1;
        sg_spin_lock(&g_vpty_lock);
        for (int i = 0; i < SG_MAX_VPTY; i++) {
            if (!g_vpty[i].active) {
                g_next_pts_id++;
                if (g_next_pts_id <= 0) g_next_pts_id = 1;
                pts_id = g_next_pts_id;
                g_vpty[i].active = 1;
                g_vpty[i].pts_id = pts_id;
                g_vpty[i].master_fd = sv[0];
                g_vpty[i].slave_fd = sv[1];
                g_vpty[i].master_dev = mst.st_dev;
                g_vpty[i].master_ino = mst.st_ino;
                g_vpty[i].slave_dev = sst.st_dev;
                g_vpty[i].slave_ino = sst.st_ino;
                g_vpty[i].term = g_sg_termios;
                g_vpty[i].ws.ws_col = 80;
                g_vpty[i].ws.ws_row = 24;
                g_vpty[i].ws.ws_xpixel = 0;
                g_vpty[i].ws.ws_ypixel = 0;
                break;
            }
        }
        sg_spin_unlock(&g_vpty_lock);
        if (pts_id < 0) {
            RAW_SVC1(__NR_close, sv[0]);
            RAW_SVC1(__NR_close, sv[1]);
            return -ENOSPC;
        }
        if (sv[0] >= 0 && sv[0] < SG_MAX_TTY_FDS) {
            g_tty_fds[sv[0]] = 1;
            g_tty_pts_id[sv[0]] = pts_id;
        }
        if (sv[1] >= 0 && sv[1] < SG_MAX_TTY_FDS) {
            g_tty_fds[sv[1]] = 1;
            g_tty_pts_id[sv[1]] = pts_id;
        }
        return sv[0];
    }
    if (ss_strncmp(guest_path, "/dev/pts/", 9) == 0) {
        *handled = 1;
        const char *end = NULL;
        unsigned long pts_id = sg_parse_u64(guest_path + 9, &end);
        if (end == guest_path + 9 || *end != '\0') return -ENOENT;
        if (pts_id == 0) return sg_open_dev_tty_fd();
        sg_spin_lock(&g_vpty_lock);
        struct sg_vpty_slot *slot = sg_vpty_find_locked((int)pts_id);
        int src = slot ? slot->slave_fd : -1;
        sg_spin_unlock(&g_vpty_lock);
        if (src < 0) return -ENOENT;
        int cmd = (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD;
        long nfd = RAW_SVC3(__NR_fcntl, src, cmd, 0);
        if (nfd >= 0 && nfd < SG_MAX_TTY_FDS) {
            sg_spin_lock(&g_vpty_lock);
            g_tty_fds[nfd] = 1;
            g_tty_pts_id[nfd] = (int)pts_id;
            sg_spin_unlock(&g_vpty_lock);
        }
        return nfd;
    }
    return -ENOENT;
}

static long sg_tty_ioctl_hook(int fd, unsigned long req, void *arg, int *handled) {
    *handled = 0;
    if (req == FIONREAD) return 0;
    if (!sg_is_stdio_fd(fd)) return 0;
    int pid = sg_pts_id_for_fd(fd);
    if (req == TIOCGWINSZ && arg) {
        *handled = 1;
        struct winsize *ws = (struct winsize *)arg;
        if (pid > 0) {
            sg_spin_lock(&g_vpty_lock);
            struct sg_vpty_slot *slot = sg_vpty_find_locked(pid);
            if (slot) *ws = slot->ws;
            else { ws->ws_col = 80; ws->ws_row = 24; ws->ws_xpixel = 0; ws->ws_ypixel = 0; }
            sg_spin_unlock(&g_vpty_lock);
            return 0;
        }
        uint16_t dims[2] = {0, 0};
        volatile struct starshell_pty_shm *shm = sg_get_pty_shm();
        if (shm) {
            vsys_pty_shm_get_dims(shm, &dims[0], &dims[1]);
        } else {
            const char *ws_file = sg_find_env("STARSHELL_WINSIZE_FILE=", 23);
            if (ws_file && *ws_file) {
                long wfd = RAW_SVC4(__NR_openat, AT_FDCWD, (long)ws_file, O_RDONLY | O_CLOEXEC, 0);
                if (wfd >= 0) {
                    if (RAW_SVC3(__NR_read, wfd, (long)dims, (long)sizeof(dims)) != (long)sizeof(dims)) {
                        dims[0] = 0; dims[1] = 0;
                    }
                    RAW_SVC1(__NR_close, wfd);
                }
            }
        }
        const char *cols = sg_find_env("COLUMNS=", 8);
        const char *rows = sg_find_env("LINES=", 6);
        ws->ws_col = dims[0] ? dims[0] : (cols ? (unsigned short)ss_atoi(cols) : 80);
        ws->ws_row = dims[1] ? dims[1] : (rows ? (unsigned short)ss_atoi(rows) : 24);
        ws->ws_xpixel = 0;
        ws->ws_ypixel = 0;
        return 0;
    }
    if (req == TIOCSWINSZ) {
        *handled = 1;
        if (pid > 0 && arg) {
            sg_spin_lock(&g_vpty_lock);
            struct sg_vpty_slot *slot = sg_vpty_find_locked(pid);
            if (slot) slot->ws = *(const struct winsize *)arg;
            sg_spin_unlock(&g_vpty_lock);
        }
        return 0;
    }
    if (req == TIOCGPGRP && arg) {
        *handled = 1;
        *(int *)arg = (int)ss_syscall1(SYS_getpgid, 0);
        return 0;
    }
    if (req == TIOCSPGRP || req == TIOCSCTTY || req == TIOCNOTTY || req == TIOCSPTLCK) {
        *handled = 1;
        return 0;
    }
    if (req == TIOCGPTN && arg) {
        *handled = 1;
        *(int *)arg = pid;
        return 0;
    }
    uint32_t req32 = (uint32_t)req;
    if ((req32 == 0x5401U /* TCGETS */ || req32 == 0x802c542aU /* TCGETS2 */) && arg) {
        *handled = 1;
        struct termios tmp;
        sg_spin_lock(&g_vpty_lock);
        struct sg_vpty_slot *slot = (pid > 0) ? sg_vpty_find_locked(pid) : NULL;
        tmp = slot ? slot->term : g_sg_termios;
        sg_spin_unlock(&g_vpty_lock);
        if (req32 == 0x802c542aU) {
            struct starshell_k_termios2 *kp2 = (struct starshell_k_termios2 *)arg;
            vsys_termios_to_k(&tmp, (struct starshell_k_termios *)kp2);
            kp2->c_ispeed = 38400;
            kp2->c_ospeed = 38400;
        } else {
            vsys_termios_to_k(&tmp, (struct starshell_k_termios *)arg);
        }
        return 0;
    }
    if ((req32 == 0x5402U || req32 == 0x5403U || req32 == 0x5404U ||
         req32 == 0x402c542bU || req32 == 0x402c542cU || req32 == 0x402c542dU) && arg) {
        *handled = 1;
        const struct starshell_k_termios *kp =
            (const struct starshell_k_termios *)arg;
        struct termios tmp;
        vsys_k_to_termios(kp, &tmp);
        if (pid > 0) {
            sg_spin_lock(&g_vpty_lock);
            struct sg_vpty_slot *slot = sg_vpty_find_locked(pid);
            if (slot) slot->term = tmp;
            sg_spin_unlock(&g_vpty_lock);
        } else {
            sg_spin_lock(&g_vpty_lock);
            g_sg_termios = tmp;
            sg_spin_unlock(&g_vpty_lock);
            sg_sync_tty_flags(&tmp);
        }
        return 0;
    }
    return 0;
}

static void sg_tty_close_hook(int fd) {
    sg_spin_lock(&g_vpty_lock);
    if (fd >= 0 && fd < SG_MAX_TTY_FDS) {
        g_tty_fds[fd] = 0;
        g_tty_pts_id[fd] = 0;
    }
    for (int i = 0; i < SG_MAX_VPTY; i++) {
        if (!g_vpty[i].active) continue;
        if (g_vpty[i].master_fd == fd) g_vpty[i].master_fd = -1;
        if (g_vpty[i].slave_fd == fd) g_vpty[i].slave_fd = -1;
        if (g_vpty[i].master_fd < 0 && g_vpty[i].slave_fd < 0) {
            g_vpty[i].active = 0;
        }
    }
    sg_spin_unlock(&g_vpty_lock);
}

/* ---- gate trace & dispatch -------------------------------------------- */
static int sg_trace_put_hex(char *b, int p, unsigned long v) {
    static const char digits[] = "0123456789abcdef";
    char tmp[16];
    int n = 0;
    if (v == 0) { b[p++] = '0'; return p; }
    while (v && n < 16) { tmp[n++] = digits[v & 0xf]; v >>= 4; }
    while (n > 0) b[p++] = tmp[--n];
    return p;
}

static int sg_trace_put_str(char *b, int p, const char *s) {
    while (*s) b[p++] = *s++;
    return p;
}

long starshell_static_gate_c(long nr, long a0, long a1, long a2, long a3,
                             long a4, long a5, uintptr_t frame) {
    if (g_gate_trace < 0) {
        const char *v = sg_find_env("STARSHELL_STATIC_GATE_TRACE=", 28);
        g_gate_trace = (v && v[0] == '1') ? 1 : 0;
    }
    if (g_full_svc_rewrite < 0) {
        const char *f = sg_find_env("STARSHELL_FULL_SVC_REWRITE=", 27);
        g_full_svc_rewrite = (f && f[0] == '1') ? 1 : 0;
    }
    if (g_gate_trace) {
        const uint64_t *f = (const uint64_t *)frame;
        uintptr_t g3 = f ? (uintptr_t)f[28] : 0;
        uintptr_t guest_sp = g3 ? (g3 + 80) : 0;
        uintptr_t node = f ? (uintptr_t)f[30] : 0;
        unsigned long slot_id = (node >= (uintptr_t)starshell_static_gate_pool_base)
            ? (unsigned long)((node - (uintptr_t)starshell_static_gate_pool_base) >> 17)
            : 0xdeadUL;
        long tid = RAW_SVC0(178 /* __NR_gettid */);
        uintptr_t bword = (uintptr_t)&starshell_static_gate_bitmap[slot_id < 2048 ? (slot_id >> 6) : 0];
        char b[160];
        int p = 0;
        p = sg_trace_put_str(b, p, "G:tid=");
        p = sg_trace_put_hex(b, p, (unsigned long)tid);
        p = sg_trace_put_str(b, p, " x8=");
        p = sg_trace_put_hex(b, p, (unsigned long)nr);
        p = sg_trace_put_str(b, p, " gsp=");
        p = sg_trace_put_hex(b, p, (unsigned long)guest_sp);
        p = sg_trace_put_str(b, p, " a16=");
        b[p++] = ((guest_sp & 15) == 0) ? '1' : '0';
        p = sg_trace_put_str(b, p, " ktsp=");
        p = sg_trace_put_hex(b, p, (unsigned long)frame);
        p = sg_trace_put_str(b, p, " slot=");
        p = sg_trace_put_hex(b, p, slot_id);
        p = sg_trace_put_str(b, p, " lse8=");
        b[p++] = ((bword & 7) == 0) ? '1' : '0';
        b[p++] = '\n';
        RAW_SVC3(64 /* __NR_write */, 2, (long)b, (long)p);
    }

    if (nr == __NR_mseal) {
        return -ENOSYS;
    }
    if (g_full_svc_rewrite) {
        if (nr == __NR_mmap) {
            return sg_full_mmap((void *)a0, (size_t)a1, (int)a2, (int)a3, (int)a4, (off_t)a5);
        }
        if (nr == __NR_mprotect) {
            return sg_full_mprotect((void *)a0, (size_t)a1, (int)a2);
        }
        if (nr == __NR_munmap) {
            return sg_full_munmap((void *)a0, (size_t)a1);
        }
    }
    return starshell_static_gate_impl(nr, a0, a1, a2, a3, a4, a5);
}

/* ---- gate stack pool ------------------------------------------------ */
#define SG_GATE_STACK_SIZE (128 * 1024)
#define SG_GATE_POOL_COUNT 2048
#define SG_GATE_BITMAP_WORDS (SG_GATE_POOL_COUNT / 64)

__attribute__((visibility("hidden"))) uint64_t starshell_static_gate_bitmap[SG_GATE_BITMAP_WORDS];
__attribute__((visibility("hidden"))) void *starshell_static_gate_pool_base;

static void *g_gate_pool_mem;
static int g_gate_ready;
static volatile int g_gate_init_lock;

static long starshell_static_execve_hook(const char *path, char *const argv[],
                                         char *const envp[]);

int starshell_static_gate_init(void) {
    if (__atomic_load_n(&g_gate_ready, __ATOMIC_ACQUIRE)) return 0;
    while (__atomic_exchange_n(&g_gate_init_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        RAW_SVC0(__NR_sched_yield);
    }
    if (__atomic_load_n(&g_gate_ready, __ATOMIC_RELAXED) ||
        __atomic_load_n(&g_hooks_set, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_gate_init_lock, 0, __ATOMIC_RELEASE);
        return 0;
    }
    unsigned long hwcap = ss_getauxval(AT_HWCAP);
    int has_atomics = (hwcap & HWCAP_ATOMICS) != 0;
    if (!has_atomics && hwcap == 0) {
        /* /proc/self/auxv may be unreadable in app sandboxes; fall back to
           the kernel-emulated EL0 ID_AA64ISAR0_EL1.Atomic field [23:20]. */
        uint64_t isar0 = 0;
        __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
        has_atomics = (((isar0 >> 20) & 0xfu) >= 2u);
    }
    if (!has_atomics) {
        __atomic_store_n(&g_gate_init_lock, 0, __ATOMIC_RELEASE);
        return -ENOSYS;
    }
    size_t total = (size_t)SG_GATE_POOL_COUNT * (size_t)SG_GATE_STACK_SIZE;
    long mem = RAW_SVC6(__NR_mmap, 0, (long)total, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ss_sys_err(mem)) {
        __atomic_store_n(&g_gate_init_lock, 0, __ATOMIC_RELEASE);
        return (int)mem;
    }
    ss_memset(starshell_static_gate_bitmap, 0xff, sizeof(starshell_static_gate_bitmap));
    starshell_static_gate_pool_base = (void *)mem;
    g_gate_pool_mem = (void *)mem;
    g_hooks.execve_hook = starshell_static_execve_hook;
    g_hooks.tty_open_hook = sg_tty_open_hook;
    g_hooks.ioctl_hook = sg_tty_ioctl_hook;
    g_hooks.close_hook = sg_tty_close_hook;
    __atomic_store_n(&g_hooks_set, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_gate_ready, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_gate_init_lock, 0, __ATOMIC_RELEASE);
    return 0;
}

void starshell_static_gate_set_env(char *const envp[]) {
    starshell_static_environ = (char **)envp;
    g_sysroot_len = 0;
    g_glibc_dir_len = 0;
    g_self_exe[0] = '\0';
    g_fake_root = -1;
    __atomic_store_n(&g_vuid_inited, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bind_mount_count, -1, __ATOMIC_RELEASE);
    sg_spin_lock(&g_vpty_lock);
    g_tty_inited = 0;
    ss_memset(g_tty_fds, 0, sizeof(g_tty_fds));
    sg_spin_unlock(&g_vpty_lock);
    g_full_svc_rewrite = -1;
    g_gate_trace = -1;
    {
        const char *f = sg_find_env("STARSHELL_FULL_SVC_REWRITE=", 27);
        g_full_svc_rewrite = (f && f[0] == '1') ? 1 : 0;
    }
}

#define SG_EXEC_STACK_SIZE (512 * 1024)

/* The loader returns int; starshell_call_on_stack() hands back a raw long in
   x0.  AArch64 writes to w0 zero-extend, so a negative loader result arrives
   as e.g. 0x00000000fffffffe and must be re-sign-extended before any < 0
   comparison -- otherwise every exec failure is reported as -ENOEXEC. */
static int sg_call_loader_on_stack(uintptr_t new_sp, const char *path,
                                   int argc, char *const argv[],
                                   char *const envp[]) {
    long rc = starshell_call_on_stack(new_sp, (void *)starshell_elf_load_and_exec,
                                      (long)path, (long)argc, (long)argv,
                                      (long)envp);
    return (int)rc;
}

static int sg_exec_script(const char *host_path, int argc, char *const argv[],
                          char *const envp[], uintptr_t new_sp) {
    long fd = RAW_SVC4(__NR_openat, AT_FDCWD, (long)host_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -ENOEXEC;
    char line[256];
    long n = RAW_SVC3(__NR_read, fd, (long)line, (long)(sizeof(line) - 1));
    RAW_SVC1(__NR_close, fd);
    if (n < 3 || line[0] != '#' || line[1] != '!') return -ENOEXEC;
    line[n] = '\0';
    char *p = line + 2;
    while (*p == ' ' || *p == '\t') p++;
    char *interp = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    int has_end = (*p == '\n' || *p == '\r' || *p == '\0');
    *p = '\0';
    if (!*interp) return -ENOEXEC;

    char *interp_arg = NULL;
    if (!has_end) {
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '\n' && *p != '\r') {
            interp_arg = p;
            while (*p && *p != '\n' && *p != '\r') p++;
            while (p > interp_arg && (p[-1] == ' ' || p[-1] == '\t')) p--;
            *p = '\0';
        }
    }

    char resolved[PATH_MAX];
    const char *use_interp = interp;
    if (interp[0] == '/' && !sg_is_passthrough(interp) &&
        sg_resolve_path(AT_FDCWD, interp, 1, resolved, sizeof(resolved)) == 0) {
        use_interp = resolved;
    }

    /* POSIX gives the shebang interpreter the *invoked* name, and tools such as
       Debian's /usr/sbin/addgroup (a symlink to adduser) dispatch on it; use the
       spelling the gate recorded before resolving the symlink sidecar. */
    const char *guest_script = sg_exec_guest_path_valid ? sg_exec_guest_path : host_path;
    if (!sg_exec_guest_path_valid && g_sysroot_len > 0 &&
        ss_strncmp(host_path, g_sysroot, (size_t)g_sysroot_len) == 0 &&
        host_path[g_sysroot_len] == '/') {
        guest_script = host_path + g_sysroot_len;
    }

    int extra = interp_arg ? 2 : 1;
    int tail = (argc > 1) ? (argc - 1) : 0;
    int new_argc = 1 + extra + tail;
    if (new_argc > 510) return -E2BIG;
    char *new_argv[512];
    int k = 0;
    new_argv[k++] = interp;
    if (interp_arg) new_argv[k++] = interp_arg;
    new_argv[k++] = (char *)guest_script;
    for (int i = 1; i < argc; i++) new_argv[k++] = argv[i];
    new_argv[k] = NULL;

    int rc = sg_call_loader_on_stack(new_sp, use_interp, new_argc, new_argv, envp);
    return rc < 0 ? rc : -ENOEXEC;
}

static long starshell_static_execve_hook(const char *path, char *const argv[],
                                         char *const envp[]) {
    if (!path || !*path) return -ENOENT;
    int argc = 0;
    while (argv && argv[argc]) argc++;
    if (g_gate_trace) {
        char b[768];
        size_t p = 0;
        ss_buf_append(b, sizeof(b), &p, "[gate_execve] in path=");
        ss_buf_append(b, sizeof(b), &p, path);
        ss_buf_append(b, sizeof(b), &p, " argc=");
        ss_buf_append_dec(b, sizeof(b), &p, argc);
        ss_buf_append(b, sizeof(b), &p, "\n");
        ss_write_fd(2, b, p);
    }
    long stk = RAW_SVC6(__NR_mmap, 0, (long)SG_EXEC_STACK_SIZE,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (ss_sys_err(stk)) {
        int rc = starshell_elf_load_and_exec(path, argc, argv, envp);
        return rc < 0 ? rc : -ENOEXEC;
    }
    uintptr_t new_sp = ((uintptr_t)stk + SG_EXEC_STACK_SIZE) & ~15UL;
    long rc = sg_call_loader_on_stack(new_sp, path, argc, argv, envp);
    if (rc == -ENOEXEC) {
        rc = sg_exec_script(path, argc, argv, envp, new_sp);
    }
    RAW_SVC2(__NR_munmap, stk, (long)SG_EXEC_STACK_SIZE);
    if (g_gate_trace) {
        char b[768];
        size_t p = 0;
        ss_buf_append(b, sizeof(b), &p, "[gate_execve] out path=");
        ss_buf_append(b, sizeof(b), &p, path);
        ss_buf_append(b, sizeof(b), &p, " rc=");
        ss_buf_append_dec(b, sizeof(b), &p, rc);
        ss_buf_append(b, sizeof(b), &p, "\n");
        ss_write_fd(2, b, p);
    }
    return rc < 0 ? (int)rc : -ENOEXEC;
}

#else /* !__aarch64__ */

int starshell_static_gate_init(void) { return -ENOSYS; }
void starshell_static_gate_set_env(char *const envp[]) { (void)envp; }
long starshell_static_gate_c(long nr, long a0, long a1, long a2, long a3,
                             long a4, long a5, uintptr_t frame) {
    (void)nr; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)frame;
    return -ENOSYS;
}

#endif /* __aarch64__ */
