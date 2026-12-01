#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include <link.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/ucontext.h>

#if defined(__aarch64__)
#define GUEST_LIB_ARCH "aarch64-linux-gnu"
#else
#define GUEST_LIB_ARCH "x86_64-linux-gnu"
#endif

static int g_crash_dbg = -1;
static char g_self_exe[PATH_MAX];

static int parse_env_bool(const char *name) {
    const char *v = getenv(name);
    return (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
}

static void starshell_cache_env_flags(void) {
    if (g_crash_dbg < 0) g_crash_dbg = parse_env_bool("STARSHELL_CRASH_DBG");
    const char *se = getenv("STARSHELL_SELF_EXE");
    if (se && *se) snprintf(g_self_exe, sizeof(g_self_exe), "%s", se);
}

const char *starshell_self_exe(void) {
    return g_self_exe[0] ? g_self_exe : getenv("STARSHELL_SELF_EXE");
}

__attribute__((constructor))
static void starshell_guest_env_init(void) {
    const char *root = starshell_guest_root();
    const char *glibc_dir = getenv("STARSHELL_GLIBC_DIR");
    if (root[0] && !getenv("STARSHELL_SYSROOT")) setenv("STARSHELL_SYSROOT", root, 0);
    if (!getenv("PATH")) {
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 0);
    }
    if (glibc_dir && glibc_dir[0]) {
        const char *cur_ld = getenv("LD_LIBRARY_PATH");
        size_t gdir_len = strlen(glibc_dir);
        if (!cur_ld || !*cur_ld) {
            char libs[PATH_MAX * 4];
            if (root[0]) {
                snprintf(libs, sizeof(libs),
                         "%s:%s/lib:%s/lib64:%s/lib/" GUEST_LIB_ARCH ":%s/usr/lib:%s/usr/lib/" GUEST_LIB_ARCH,
                         glibc_dir, root, root, root, root, root);
            } else {
                snprintf(libs, sizeof(libs), "%s", glibc_dir);
            }
            setenv("LD_LIBRARY_PATH", libs, 1);
        } else if (strncmp(cur_ld, glibc_dir, gdir_len) != 0 ||
                   (cur_ld[gdir_len] != ':' && cur_ld[gdir_len] != '\0')) {
            char libs[PATH_MAX * 4];
            snprintf(libs, sizeof(libs), "%s:%s", glibc_dir, cur_ld);
            setenv("LD_LIBRARY_PATH", libs, 1);
        }
        if (!getenv("LD_PRELOAD")) {
            char preload[PATH_MAX];
            snprintf(preload, sizeof(preload), "%s/libfs_shim_glibc.so", glibc_dir);
            setenv("LD_PRELOAD", preload, 0);
        }
    }
    starshell_cache_env_flags();
    /* Snapshot the env list first, then pin the musl-side host bridge once and
       drop STARSHELL_HOST_OPS from the guest environment (the random cookie is
       validated inside the getter). */
    starshell_rt_env_snapshot();
    (void)starshell_host_ops_get();

    typedef void (*reg_hooks_fn)(const struct starshell_gate_hooks *);
    reg_hooks_fn reg = (reg_hooks_fn)dlsym(RTLD_DEFAULT, "__starshell_register_hooks");
    if (reg) {
        struct starshell_gate_hooks hooks = {
            .execve_hook = starshell_execve_gate,
            .tty_open_hook = starshell_tty_open_hook,
            .ioctl_hook = starshell_tty_ioctl_hook,
            .close_hook = starshell_tty_close_hook,
            .exec_name_hook = starshell_exec_name_hook,
        };
        reg(&hooks);
    }
}

#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif

/* Kernel struct linux_dirent64.  The gate folds .starshell_sym sidecars into
   guest-visible getdents64 results, so /proc/self/fd can be scanned with raw
   syscalls instead of opendir/readdir/dirent.h. */
struct shim_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

/* Collect every open fd in [first, last] from /proc/self/fd.  Returns the
   number collected, or -1 when the directory could not be opened. */
static int shim_collect_open_fds(unsigned int first, unsigned int last, int *fds, int cap) {
    int dfd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/fd",
                           O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dfd < 0) return -1;
    int nfds = 0;
    char buf[4096];
    for (;;) {
        long len = (long)syscall(SYS_getdents64, dfd, buf, sizeof(buf));
        if (len <= 0) break;
        for (long off = 0; off < len;) {
            struct shim_dirent64 *d = (struct shim_dirent64 *)(buf + off);
            if (d->d_reclen < 19 || off + (long)d->d_reclen > len) {
                off = len;
                break;
            }
            off += (long)d->d_reclen;
            if (d->d_name[0] < '0' || d->d_name[0] > '9') continue;
            unsigned int fd = (unsigned int)atoi(d->d_name);
            if ((int)fd != dfd && fd >= first && fd <= last && nfds < cap) fds[nfds++] = (int)fd;
        }
    }
    syscall(SYS_close, dfd);
    return nfds;
}

__attribute__((visibility("default")))
int close_range(unsigned int first, unsigned int last, int flags) {
    int fds[1024];
    int nfds = shim_collect_open_fds(first, last, fds, 1024);
    if (nfds >= 0) {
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

#if defined(__aarch64__)
#define OHOS_UC_PC(uc) ((uintptr_t)(uc)->uc_mcontext.pc)
#define OHOS_UC_LR(uc) ((uintptr_t)(uc)->uc_mcontext.regs[30])
#else
#define OHOS_UC_PC(uc) ((uintptr_t)(uc)->uc_mcontext.gregs[REG_RIP])
#define OHOS_UC_LR(uc) ((uintptr_t)(uc)->uc_mcontext.gregs[REG_RBP])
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
    const char *name = (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "main";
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
            "[SIG%d] code=%d sys=%d addr=%p pc=0x%lx(%s+0x%lx) lr=0x%lx(%s+0x%lx)\n",
            sig, si ? si->si_code : -1, si ? si->si_syscall : -1,
            si ? si->si_addr : NULL,
            (unsigned long)pc, cl.pc_mod ? cl.pc_mod : "?", (unsigned long)cl.pc_off,
            (unsigned long)lr, cl.lr_mod ? cl.lr_mod : "?", (unsigned long)cl.lr_off);
    if (len > 0) {
        ssize_t ignored = write(STDERR_FILENO, buf, (size_t)len);
        (void)ignored;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static char crash_alt_stack[64 * 1024];

__attribute__((constructor))
static void starshell_crash_dbg_init(void) {
    starshell_cache_env_flags();
    if (g_crash_dbg <= 0) return;
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = crash_alt_stack;
    ss.ss_size = sizeof(crash_alt_stack);
    sigaltstack(&ss, NULL);
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE };
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = starshell_crash_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
        sigemptyset(&sa.sa_mask);
        sigaction(sigs[i], &sa, NULL);
    }
}
#endif
