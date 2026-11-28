#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include <dirent.h>
#include <link.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <ucontext.h>
#include <sys/ucontext.h>

#if defined(__aarch64__)
#define GUEST_LIB_ARCH "aarch64-linux-gnu"
#else
#define GUEST_LIB_ARCH "x86_64-linux-gnu"
#endif

static int g_fake_root = -1;
static int g_jit_dbg = -1;
static int g_crash_dbg = -1;
static char g_self_exe[PATH_MAX];

static int parse_env_bool(const char *name) {
    const char *v = getenv(name);
    return (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
}

static void starshell_cache_env_flags(void) {
    if (g_fake_root < 0) g_fake_root = parse_env_bool("STARSHELL_FAKE_ROOT");
    if (g_jit_dbg < 0) g_jit_dbg = parse_env_bool("STARSHELL_JIT_DBG");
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
    } else {
        if (root[0] && !getenv("LD_LIBRARY_PATH")) {
            char libs[PATH_MAX * 4];
            snprintf(libs, sizeof(libs),
                     "%s/lib:%s/lib64:%s/lib/" GUEST_LIB_ARCH ":%s/usr/lib:%s/usr/lib/" GUEST_LIB_ARCH,
                     root, root, root, root, root);
            setenv("LD_LIBRARY_PATH", libs, 0);
        }
        if (root[0] && !getenv("LD_PRELOAD")) {
            char preload[PATH_MAX];
            snprintf(preload, sizeof(preload), "%s/lib/libfs_shim_glibc.so", root);
            setenv("LD_PRELOAD", preload, 0);
        }
    }
    starshell_cache_env_flags();
    starshell_rt_env_snapshot();
}

__attribute__((visibility("default")))
long syscall(long number, ...) {
    if (number == 425 /* io_uring_setup */ ||
        number == 426 /* io_uring_enter */ ||
        number == 427 /* io_uring_register */) {
        errno = ENOSYS;
        return -1;
    }
    static long (*real)(long, ...);
    if (!real) real = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    va_list ap;
    va_start(ap, number);
    long a0 = va_arg(ap, long);
    long a1 = va_arg(ap, long);
    long a2 = va_arg(ap, long);
    long a3 = va_arg(ap, long);
    long a4 = va_arg(ap, long);
    long a5 = va_arg(ap, long);
    va_end(ap);
    return real ? real(number, a0, a1, a2, a3, a4, a5) : -1;
}

#define STARSHELL_PRCTL_JIT 0x6a6974L

static void starshell_jit_enable(void) {
    syscall(SYS_prctl, STARSHELL_PRCTL_JIT, 0, 0, 0, 0);
}

__attribute__((visibility("default")))
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    static void *(*real)(void *, size_t, int, int, int, off_t);
    if (!real) real = (void *(*)(void *, size_t, int, int, int, off_t))dlsym(RTLD_NEXT, "mmap");
    void *p = real ? real(addr, length, prot, flags, fd, offset)
                   : (void *)syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
    if (p != MAP_FAILED || (prot & PROT_EXEC) == 0) return p;
    int saved = errno;
    if (g_jit_dbg > 0) dprintf(2, "[jit] mmap prot=%x errno=%d\n", prot, saved);
    if (saved != EACCES && saved != EPERM && saved != ENOMEM && saved != EINVAL) { errno = saved; return p; }
    starshell_jit_enable();
    p = real ? real(addr, length, prot, flags, fd, offset)
             : (void *)syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
    int retry_errno = errno;
    if (p == MAP_FAILED && (retry_errno == EACCES || retry_errno == EPERM) &&
        fd >= 0 && (flags & MAP_ANONYMOUS) == 0 && (prot & PROT_WRITE) == 0) {
        int anon_flags = MAP_PRIVATE | MAP_ANONYMOUS | (flags & MAP_FIXED);
        void *anon = real ? real(addr, length, PROT_READ | PROT_WRITE, anon_flags, -1, 0)
                          : (void *)syscall(SYS_mmap, addr, length, PROT_READ | PROT_WRITE, anon_flags, -1, 0);
        if (anon != MAP_FAILED) {
            size_t done = 0;
            while (done < length) {
                ssize_t r = pread(fd, (char *)anon + done, length - done, offset + (off_t)done);
                if (r <= 0) {
                    if (r < 0 && errno == EINTR) continue;
                    break;
                }
                done += (size_t)r;
            }
            __builtin___clear_cache((char *)anon, (char *)anon + length);
            static int (*real_mprotect)(void *, size_t, int);
            if (!real_mprotect) real_mprotect = (int (*)(void *, size_t, int))dlsym(RTLD_NEXT, "mprotect");
            int mrc = real_mprotect ? real_mprotect(anon, length, prot)
                                    : (int)syscall(SYS_mprotect, anon, length, prot);
            if (mrc == 0) {
                errno = saved;
                return anon;
            }
            munmap(anon, length);
        }
    }
    errno = (p == MAP_FAILED) ? retry_errno : saved;
    return p;
}

__attribute__((visibility("default")))
void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) {
    return mmap(addr, length, prot, flags, fd, (off_t)offset);
}

__attribute__((visibility("default")))
int mprotect(void *addr, size_t len, int prot) {
    static int (*real)(void *, size_t, int);
    if (!real) real = (int (*)(void *, size_t, int))dlsym(RTLD_NEXT, "mprotect");
    int rc = real ? real(addr, len, prot) : (int)syscall(SYS_mprotect, addr, len, prot);
    if (rc == 0 || (prot & PROT_EXEC) == 0) return rc;
    int saved = errno;
    if (g_jit_dbg > 0) dprintf(2, "[jit] mprotect prot=%x errno=%d\n", prot, saved);
    if (saved != EACCES && saved != EPERM && saved != ENOMEM && saved != EINVAL) { errno = saved; return rc; }
    starshell_jit_enable();
    rc = real ? real(addr, len, prot) : (int)syscall(SYS_mprotect, addr, len, prot);
    int retry_errno = errno;
    errno = rc == 0 ? saved : retry_errno;
    return rc;
}

int starshell_fake_root(void) {
    if (g_fake_root < 0) starshell_cache_env_flags();
    return g_fake_root > 0;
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

__attribute__((visibility("default")))
int getsockopt(int sockfd, int level, int optname, void *optval, socklen_t *optlen) {
    static int (*real)(int, int, int, void *, socklen_t *);
    if (!real) real = (int (*)(int, int, int, void *, socklen_t *))dlsym(RTLD_NEXT, "getsockopt");
    int rc = real ? real(sockfd, level, optname, optval, optlen) : -1;
    if (rc == 0 && level == SOL_SOCKET && optname == SO_PEERCRED &&
        optval && optlen && *optlen >= sizeof(struct ucred) && starshell_fake_root()) {
        struct ucred *cred = (struct ucred *)optval;
        uid_t real_uid = (uid_t)syscall(SYS_getuid);
        if (cred->uid == real_uid) {
            cred->uid = 0;
            cred->gid = 0;
        }
    }
    return rc;
}

__attribute__((visibility("default")))
int chown(const char *p, uid_t o, gid_t g) { (void)p; (void)o; (void)g; return starshell_fake_root() ? 0 : -1; }
__attribute__((visibility("default")))
int lchown(const char *p, uid_t o, gid_t g) { (void)p; (void)o; (void)g; return starshell_fake_root() ? 0 : -1; }
__attribute__((visibility("default")))
int fchown(int fd, uid_t o, gid_t g) { (void)fd; (void)o; (void)g; return starshell_fake_root() ? 0 : -1; }
__attribute__((visibility("default")))
int fchownat(int d, const char *p, uid_t o, gid_t g, int f) { (void)d; (void)p; (void)o; (void)g; (void)f; return starshell_fake_root() ? 0 : -1; }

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
            if ((int)fd != dfd && fd >= first && fd <= last && nfds < 1024) fds[nfds++] = (int)fd;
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

static void *g_own_crash_handler_ptr = NULL;

__attribute__((visibility("default")))
int sigaction(int sig, const struct sigaction *act, struct sigaction *oldact) {
    static int (*real)(int, const struct sigaction *, struct sigaction *);
    if (!real) real = (int (*)(int, const struct sigaction *, struct sigaction *))dlsym(RTLD_NEXT, "sigaction");
    if (g_crash_dbg > 0 && act &&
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

__attribute__((constructor))
static void starshell_crash_dbg_init(void) {
    starshell_cache_env_flags();
    if (g_crash_dbg <= 0) return;
    starshell_install_crash_handlers();
}

static int shim_readdir_filter_name(DIR *dirp, char *d_name, unsigned char *d_type) {
    size_t nlen = strlen(d_name);
    size_t slen = sizeof(SYM_SUFFIX) - 1;
    if (nlen <= slen || strcmp(d_name + nlen - slen, SYM_SUFFIX) != 0) {
        return 1;
    }
    char base[256];
    size_t blen = nlen - slen;
    if (blen >= sizeof(base)) return 1;
    memcpy(base, d_name, blen);
    base[blen] = '\0';
    int dfd = dirfd(dirp);
    struct stat st;
    if (dfd >= 0 && syscall(SYS_newfstatat, dfd, base, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        return 0; /* Real entry exists; hide duplicate sidecar. */
    }
    d_name[blen] = '\0';
    *d_type = DT_LNK;
    return 1;
}

__attribute__((visibility("default")))
struct dirent *readdir(DIR *dirp) {
    static struct dirent *(*real)(DIR *);
    if (!real) real = (struct dirent *(*)(DIR *))dlsym(RTLD_NEXT, "readdir");
    if (!real) return NULL;
    struct dirent *de;
    while ((de = real(dirp)) != NULL) {
        if (shim_readdir_filter_name(dirp, de->d_name, &de->d_type)) return de;
    }
    return NULL;
}

__attribute__((visibility("default")))
struct dirent64 *readdir64(DIR *dirp) {
    static struct dirent64 *(*real)(DIR *);
    if (!real) real = (struct dirent64 *(*)(DIR *))dlsym(RTLD_NEXT, "readdir64");
    if (!real) return NULL;
    struct dirent64 *de;
    while ((de = real(dirp)) != NULL) {
        if (shim_readdir_filter_name(dirp, de->d_name, &de->d_type)) return de;
    }
    return NULL;
}
#endif
