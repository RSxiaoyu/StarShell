#define _GNU_SOURCE
#include "elfloader.h"
#include "qemu_host.h"

#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>

#ifndef SYS_getdents64
#if defined(__x86_64__)
#define SYS_getdents64 217
#else
#define SYS_getdents64 61 /* aarch64 __NR_getdents64 */
#endif
#endif
#include <sys/stat.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef PR_SET_JIT
#define PR_SET_JIT 0x6a6974L /* ASCII 'jit' */
#endif

#define PAGE_SZ 4096UL
#define PAGE_DOWN(x) ((x) & ~(PAGE_SZ - 1))
#define PAGE_UP(x)   (((x) + PAGE_SZ - 1) & ~(PAGE_SZ - 1))

/* MAP_FIXED_NOREPLACE keeps ET_EXEC from silently clobbering a live host
   mapping at its link-time address. Fall back to the value from <linux/mman.h>
   on toolchains that predate the wrapper header. */
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

/* Limits for untrusted ELF images: a malformed header must fail closed
   (-ENOEXEC) before a single byte is mapped. */
#define ELF_MAX_PHDRS      1024u
#define ELF_MAX_LOAD_SEGS  64u
#define ELF_MAX_LOAD_SPAN  (1024UL * 1024UL * 1024UL) /* 1 GiB of virtual span */

static void flush_icache_range(uintptr_t start, size_t len) {
#if defined(__aarch64__)
    uintptr_t end = start + len;
    uintptr_t p;
    for (p = start & ~63UL; p < end; p += 64) {
        __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
    for (p = start & ~63UL; p < end; p += 64) {
        __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
#else
    __builtin___clear_cache((char *)start, (char *)(start + len));
#endif
}

/* The guest shim provides the runtime-environment merge. Weak so the same
   loader links into the host procmgr where that shim is absent. */
extern char **starshell_env_merge(char *const envp[]) __attribute__((weak));

static const char *env_lookup(char *const envp[], const char *key) {
    if (!envp) return NULL;
    size_t key_len = strlen(key);
    for (int i = 0; envp[i]; i++) {
        if (strncmp(envp[i], key, key_len) == 0) return envp[i] + key_len;
    }
    return NULL;
}

/* Defined with the exec-time snapshot helpers; declared here because the ELF
   header buffer must already live outside the ET_EXEC clobber range. */
static void *xmap(size_t bytes);
static void xunmap(void *p, size_t bytes);

static int elf_prot_to_mmap(uint32_t p_flags) {
    int prot = 0;
    if (p_flags & PF_R) prot |= PROT_READ;
    if (p_flags & PF_W) prot |= PROT_WRITE;
    if (p_flags & PF_X) prot |= PROT_EXEC;
    return prot;
}

/* `off`/`len` come straight from the file; subtract instead of adding so the
   containment check itself can never wrap. */
static int elf_range_ok(uint64_t off, uint64_t len, uint64_t limit) {
    return off <= limit && len <= limit - off;
}

/* Header geometry that every later pread/mmap depends on. */
static int validate_elf_ehdr(const Elf64_Ehdr *ehdr, uint64_t file_size) {
    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) {
        return -ENOEXEC;
    }
    if (ehdr->e_phentsize != sizeof(Elf64_Phdr)) {
        return -ENOEXEC;
    }
    if (ehdr->e_phnum == 0 || ehdr->e_phnum > ELF_MAX_PHDRS) {
        return -ENOEXEC;
    }
    uint64_t ph_bytes = (uint64_t)ehdr->e_phnum * sizeof(Elf64_Phdr);
    if (!elf_range_ok(ehdr->e_phoff, ph_bytes, file_size)) {
        return -ENOEXEC;
    }
    return 0;
}

/* Cross-checks the program headers against the real file size: PT_LOAD bounds,
   p_filesz/p_memsz monotonicity, vaddr arithmetic and the PT_INTERP string.
   On success it reports the PT_LOAD virtual span and the interpreter path
   (empty when the image is static). Nothing is mapped when this fails. */
static int validate_elf_image(int fd, const Elf64_Ehdr *ehdr, const Elf64_Phdr *phdrs,
                              uint64_t file_size, uintptr_t *out_min_vaddr,
                              uintptr_t *out_max_vaddr, char *interp_path, size_t interp_cap) {
    if (interp_path && interp_cap > 0) {
        interp_path[0] = '\0';
    }
    uintptr_t min_vaddr = UINTPTR_MAX;
    uintptr_t max_vaddr = 0;
    unsigned load_segs = 0;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const Elf64_Phdr *ph = &phdrs[i];
        if (ph->p_type == PT_LOAD) {
            if (ph->p_memsz == 0) {
                continue; /* nothing to map or protect */
            }
            if (ph->p_filesz > ph->p_memsz) {
                return -ENOEXEC;
            }
            if (!elf_range_ok(ph->p_offset, ph->p_filesz, file_size)) {
                return -ENOEXEC;
            }
            if (ph->p_vaddr > (uint64_t)UINTPTR_MAX - ph->p_memsz) {
                return -ENOEXEC; /* p_vaddr + p_memsz would wrap */
            }
            if (++load_segs > ELF_MAX_LOAD_SEGS) {
                return -ENOEXEC;
            }
            if ((uintptr_t)ph->p_vaddr < min_vaddr) {
                min_vaddr = (uintptr_t)ph->p_vaddr;
            }
            uintptr_t seg_end = (uintptr_t)(ph->p_vaddr + ph->p_memsz);
            if (seg_end > max_vaddr) {
                max_vaddr = seg_end;
            }
        } else if (ph->p_type == PT_INTERP && interp_path && interp_cap > 0) {
            if (ph->p_filesz == 0 || !elf_range_ok(ph->p_offset, ph->p_filesz, file_size)) {
                return -ENOEXEC;
            }
            size_t len = ph->p_filesz < interp_cap ? (size_t)ph->p_filesz : interp_cap - 1;
            if (pread(fd, interp_path, len, (off_t)ph->p_offset) != (ssize_t)len) {
                return -ENOEXEC;
            }
            interp_path[len] = '\0';
        }
    }
    if (load_segs == 0 || min_vaddr >= max_vaddr) {
        return -ENOEXEC;
    }
    /* PAGE_UP(max_vaddr) and the resulting span must not wrap. */
    if (max_vaddr > UINTPTR_MAX - (PAGE_SZ - 1)) {
        return -ENOEXEC;
    }
    if (PAGE_UP(max_vaddr) - PAGE_DOWN(min_vaddr) > (uintptr_t)ELF_MAX_LOAD_SPAN) {
        return -ENOEXEC;
    }
    *out_min_vaddr = min_vaddr;
    *out_max_vaddr = max_vaddr;
    return 0;
}

static int load_elf_image(const char *path,
                          starshell_elf_info_t *out,
                          char *interp_path,
                          size_t interp_cap,
                          void **mapped_base,
                          size_t *mapped_span) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        int err = errno;
        dprintf(STDERR_FILENO, "[elfloader] open %s failed errno=%d\n", path, err);
        return -err;
    }

    Elf64_Ehdr ehdr;
    if (pread(fd, &ehdr, sizeof(ehdr), 0) != (ssize_t)sizeof(ehdr)) {
        close(fd);
        return -ENOEXEC;
    }
#if defined(__aarch64__)
    const uint16_t expected_machine = EM_AARCH64;
#elif defined(__x86_64__)
    const uint16_t expected_machine = EM_X86_64;
#else
#error "elfloader: unsupported architecture"
#endif
    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
        ehdr.e_ident[EI_VERSION] != EV_CURRENT ||
        ehdr.e_version != EV_CURRENT ||
        ehdr.e_machine != expected_machine) {
        close(fd);
        return -ENOEXEC;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return -ENOEXEC;
    }
    uint64_t file_size = (uint64_t)st.st_size;

    int rc = validate_elf_ehdr(&ehdr, file_size);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = xmap(ph_bytes);
    if (phdrs == MAP_FAILED) {
        close(fd);
        return -ENOMEM;
    }
    if (pread(fd, phdrs, ph_bytes, (off_t)ehdr.e_phoff) != (ssize_t)ph_bytes) {
        munmap(phdrs, ph_bytes);
        close(fd);
        return -ENOEXEC;
    }

    uintptr_t min_vaddr = 0;
    uintptr_t max_vaddr = 0;
    rc = validate_elf_image(fd, &ehdr, phdrs, file_size, &min_vaddr, &max_vaddr,
                            interp_path, interp_cap);
    if (rc != 0) {
        munmap(phdrs, ph_bytes);
        close(fd);
        return rc;
    }

    size_t total_span = PAGE_UP(max_vaddr) - PAGE_DOWN(min_vaddr);

    /* ET_EXEC must land on its link-time addresses. Prefer
       MAP_FIXED_NOREPLACE so a colliding host mapping fails with EEXIST
       instead of being silently replaced; pre-4.17 kernels return EINVAL for
       the unknown flag, so fall back to MAP_FIXED exactly once. */
    void *hint = (ehdr.e_type == ET_DYN) ? NULL : (void *)PAGE_DOWN(min_vaddr);
    int map_flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (ehdr.e_type == ET_EXEC) {
        map_flags |= MAP_FIXED_NOREPLACE;
    }
    void *base = mmap(hint, total_span, PROT_READ | PROT_WRITE, map_flags, -1, 0);
    if (base == MAP_FAILED && ehdr.e_type == ET_EXEC && errno == EINVAL) {
        map_flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
        base = mmap(hint, total_span, PROT_READ | PROT_WRITE, map_flags, -1, 0);
    }
    if (base == MAP_FAILED && ehdr.e_type == ET_EXEC && errno == EEXIST) {
        /* The exec child inherits the app address space, and on HarmonyOS the
           app image itself can occupy the low link-time base of non-PIE guest
           binaries (python3.14 / gcc-15 / cc1 at 0x400000). Replace the
           overlapping inherited range atomically with MAP_FIXED: a separate
           munmap() would leave a window where the range is unmapped, and a
           posix_spawn child executing cc1 faulted inside that window. */
        map_flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
        base = mmap(hint, total_span, PROT_READ | PROT_WRITE, map_flags, -1, 0);
    }
    if (base == MAP_FAILED) {
        int err = errno;
        munmap(phdrs, ph_bytes);
        close(fd);
        return -err;
    }

    uintptr_t load_bias = (ehdr.e_type == ET_DYN)
                              ? ((uintptr_t)base - PAGE_DOWN(min_vaddr))
                              : 0;

    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
        uintptr_t seg_start = load_bias + phdrs[i].p_vaddr;
        if (phdrs[i].p_filesz > 0) {
            ssize_t got = pread(fd, (void *)seg_start, phdrs[i].p_filesz, (off_t)phdrs[i].p_offset);
            if (got != (ssize_t)phdrs[i].p_filesz) {
                munmap(base, total_span);
                munmap(phdrs, ph_bytes);
                close(fd);
                return -EIO;
            }
        }
        int prot = elf_prot_to_mmap(phdrs[i].p_flags);
        uintptr_t page_start = PAGE_DOWN(seg_start);
        uintptr_t page_end = PAGE_UP(seg_start + phdrs[i].p_memsz);
        if (prot & PROT_EXEC) {
            flush_icache_range(page_start, page_end - page_start);
            prctl(PR_SET_JIT, 0, 0, 0, 0);
            int mrc = mprotect((void *)page_start, page_end - page_start, prot);
            int merr = errno;
            if (mrc != 0 && (prot & PROT_WRITE)) {
                mrc = mprotect((void *)page_start, page_end - page_start, prot & ~PROT_WRITE);
                merr = errno;
            }
            if (mrc != 0) {
                munmap(base, total_span);
                munmap(phdrs, ph_bytes);
                close(fd);
                return -merr;
            }
        } else if (mprotect((void *)page_start, page_end - page_start, prot) != 0) {
            int err = errno;
            munmap(base, total_span);
            munmap(phdrs, ph_bytes);
            close(fd);
            return -err;
        }
    }

    /* e_phoff is a file offset. Translate it to the virtual address of the
       program headers through the PT_LOAD segment that contains them; for
       ET_DYN the first segment usually maps offset 0 at vaddr 0, but ET_EXEC
       binaries (e.g. Ubuntu's python3.12) map it at 0x400000, where a raw
       e_phoff would point into unmapped memory and crash the guest ld.so. */
    uintptr_t phdr_vaddr = ehdr.e_phoff;
    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        if (ehdr.e_phoff >= phdrs[i].p_offset &&
            ehdr.e_phoff < phdrs[i].p_offset + phdrs[i].p_filesz) {
            phdr_vaddr = phdrs[i].p_vaddr + (ehdr.e_phoff - phdrs[i].p_offset);
            break;
        }
    }

    out->entry = load_bias + ehdr.e_entry;
    out->phdr = load_bias + phdr_vaddr;
    out->phent = ehdr.e_phentsize;
    out->phnum = ehdr.e_phnum;
    out->load_bias = load_bias;
    if (mapped_base) *mapped_base = base;
    if (mapped_span) *mapped_span = total_span;

    munmap(phdrs, ph_bytes);
    close(fd);
    return 0;
}

/* Kernel-side sigaction layout (asm-generic): handler, flags, restorer, mask. */
struct starshell_kernel_sigaction {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

static int starshell_raw_rt_sigaction(int sig,
                                      const struct starshell_kernel_sigaction *act,
                                      struct starshell_kernel_sigaction *oact) {
    return (int)syscall(SYS_rt_sigaction, sig, act, oact, sizeof(unsigned long));
}

/* Emulate the kernel's execve() signal reset: handlers other than SIG_IGN go
   back to SIG_DFL, the mask is cleared and the alternate stack is dropped.
   The kernel layout is used on purpose: libc's sigaction()/signal() wrappers
   take glibc's abort rwlock for SIGABRT, and a posix_spawn child inherits that
   lock read-locked from the suspended parent (__spawni holds it across clone),
   so the public wrapper deadlocks the spawned child before it can run. */
void starshell_reset_signal_state_for_exec(void) {
    for (int sig = 1; sig <= 64; sig++) {
        if (sig == SIGKILL || sig == SIGSTOP) continue;
        struct starshell_kernel_sigaction cur;
        memset(&cur, 0, sizeof(cur));
        if (starshell_raw_rt_sigaction(sig, NULL, &cur) != 0) continue;
        if (cur.handler != SIG_DFL && cur.handler != SIG_IGN) {
            struct starshell_kernel_sigaction dfl;
            memset(&dfl, 0, sizeof(dfl));
            dfl.handler = SIG_DFL;
            starshell_raw_rt_sigaction(sig, &dfl, NULL);
        }
    }
    sigset_t empty_mask;
    sigemptyset(&empty_mask);
    sigprocmask(SIG_SETMASK, &empty_mask, NULL);
    stack_t dis_ss;
    memset(&dis_ss, 0, sizeof(dis_ss));
    dis_ss.ss_flags = SS_DISABLE;
    sigaltstack(&dis_ss, NULL);
}

static void crash_dbg_handler(int sig, siginfo_t *info, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t pc = 0;
#if defined(__aarch64__)
    if (uc) pc = (uintptr_t)uc->uc_mcontext.pc;
#endif
    uint32_t insn = 0;
    if (pc >= 4096) insn = *(volatile uint32_t *)pc;
    dprintf(STDERR_FILENO, "[STARSHELL_CRASH_DBG] pid=%d sig=%d addr=%p pc=%p insn=0x%08x\n",
            (int)getpid(), sig, info ? info->si_addr : NULL, (void *)pc, insn);
    int mfd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (mfd >= 0) {
        char mbuf[4096];
        ssize_t n = read(mfd, mbuf, sizeof(mbuf) - 1);
        if (n > 0) {
            mbuf[n] = '\0';
            char *line = mbuf;
            while (line && *line) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = '\0';
                unsigned long lo = 0, hi = 0;
                if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 && pc >= lo && pc < hi) {
                    dprintf(STDERR_FILENO, "[STARSHELL_CRASH_DBG] map: %s (off=0x%lx)\n",
                            line, (unsigned long)(pc - lo));
                    break;
                }
                line = nl ? nl + 1 : NULL;
            }
        }
        close(mfd);
    }
    {
        struct starshell_kernel_sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.handler = SIG_DFL;
        starshell_raw_rt_sigaction(sig, &dfl, NULL);
    }
}

/* The ET_EXEC collision fallback below clears the inherited low image (e.g.
   appspawn + the host libc brk heap around 0x400000) so a non-PIE guest can
   land on its link-time base. Any loader state that must survive that mapping
   is therefore allocated with mmap(NULL), which the kernel places high, never
   with malloc/strdup. This keeps argv/envp/elf_path/ProgramHeaders valid even
   though the low heap may be unmapped (cc1 is ~47 MB and does clobber it). */
static void *xmap(size_t bytes) {
    return mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static void xunmap(void *p, size_t bytes) {
    if (p && p != MAP_FAILED) munmap(p, bytes);
}

static void free_str_mmap(char *s) {
    if (s && s != MAP_FAILED) xunmap(s, strlen(s) + 1);
}

static char *dup_str_mmap(const char *s) {
    size_t len = strlen(s) + 1;
    char *copy = xmap(len);
    if (copy != MAP_FAILED) memcpy(copy, s, len);
    return copy;
}

static void free_strv(char **v) {
    if (!v) return;
    size_t n = 0;
    for (; v[n]; n++) {
        if (v[n] != MAP_FAILED) xunmap(v[n], strlen(v[n]) + 1);
    }
    xunmap(v, (n + 1) * sizeof(char *));
}

static char **dup_strv(char *const src[], int *count) {
    int n = 0;
    while (src && src[n]) n++;
    char **copy = xmap(((size_t)n + 1) * sizeof(char *));
    if (copy == MAP_FAILED) {
        *count = -1;
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        size_t len = strlen(src[i]) + 1;
        copy[i] = xmap(len);
        if (copy[i] == MAP_FAILED) {
            copy[i] = NULL;
            free_strv(copy);
            *count = -1;
            return NULL;
        }
        memcpy(copy[i], src[i], len);
    }
    copy[n] = NULL;
    *count = n;
    return copy;
}

/* ---- Pure static ELF dispatch (no PT_INTERP) ------------------------------
 *
 * Static binaries bypass glibc/ld.so and issue raw svc #0, so they cannot run
 * in-process on the sandbox.  Instead the already-forked guest child loads the
 * optional user-mode emulator (libqemu_aarch64.so) and hands the guest image to
 * it.  The host parent process must never dlopen this library. */

/* Classify an ELF from its header + program headers without mapping the image:
   a pure static ELF (no PT_INTERP) is dispatched to the emulator, which maps and
   reads the file itself.  Returns 1 static, 0 dynamic, or a negative errno. */
static int elf_detect_static(const char *path) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        int err = errno;
        dprintf(STDERR_FILENO, "[elfloader] open %s failed errno=%d\n", path, err);
        return -err;
    }

    Elf64_Ehdr ehdr;
    if (pread(fd, &ehdr, sizeof(ehdr), 0) != (ssize_t)sizeof(ehdr)) {
        close(fd);
        return -ENOEXEC;
    }
#if defined(__aarch64__)
    const uint16_t expected_machine = EM_AARCH64;
#elif defined(__x86_64__)
    const uint16_t expected_machine = EM_X86_64;
#else
#error "elfloader: unsupported architecture"
#endif
    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
        ehdr.e_ident[EI_VERSION] != EV_CURRENT ||
        ehdr.e_version != EV_CURRENT ||
        ehdr.e_machine != expected_machine) {
        close(fd);
        return -ENOEXEC;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return -ENOEXEC;
    }
    int rc = validate_elf_ehdr(&ehdr, (uint64_t)st.st_size);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = xmap(ph_bytes);
    if (phdrs == MAP_FAILED) {
        close(fd);
        return -ENOMEM;
    }
    if (pread(fd, phdrs, ph_bytes, (off_t)ehdr.e_phoff) != (ssize_t)ph_bytes) {
        munmap(phdrs, ph_bytes);
        close(fd);
        return -ENOEXEC;
    }

    int dynamic = 0;
    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        if (phdrs[i].p_type == PT_INTERP) {
            dynamic = 1;
            break;
        }
    }
    munmap(phdrs, ph_bytes);
    close(fd);
    return dynamic ? 0 : 1;
}

/* Hand a pure static image to the in-process user-mode emulator.  A clean
   guest exit never returns (the emulator exits the process); a negative errno
   means the emulator could not be started. */
static int dispatch_static_emulator(const char *elf_path, int argc,
                                    char *const argv[], char *const envp[]) {
    const char *qemu_dbg = env_lookup(envp, "STARSHELL_QEMU_DBG=");
    int qemu_rc;
#ifdef STARSHELL_GLIBC_EXEC
    /* Guest (glibc) process: the OHOS-built emulator library cannot be loaded
     * by the guest loader, so hand off through the musl runtime published in
     * STARSHELL_HOST_OPS. */
    if (qemu_dbg && *qemu_dbg && qemu_dbg[0] != '0') {
        dprintf(STDERR_FILENO,
                "[elfloader] qemu static (guest bridge): %s (%u args)\n",
                elf_path, (unsigned)argc);
    }
    qemu_rc = starshell_qemu_guest_dispatch(elf_path, argc, argv, envp);
#else
    if (qemu_dbg && *qemu_dbg && qemu_dbg[0] != '0') {
        dprintf(STDERR_FILENO,
                "[elfloader] qemu static: %s (%u args) via %s\n",
                elf_path, (unsigned)argc, STARSHELL_QEMU_LIB);
    }
    qemu_rc = starshell_qemu_host_dispatch(elf_path, argc, argv, envp);
#endif
    /* The emulator normally hands the guest to exit_group() and never returns;
     * a non-negative return is only a defensive fallback meaning the guest
     * process is done. */
    if (qemu_rc >= 0) _exit(qemu_rc);
    dprintf(STDERR_FILENO, "[elfloader] static ELF %s: emulator failed rc=%d\n",
            elf_path, qemu_rc);
    return qemu_rc;
}

/* Release every mapping created before the guest stack layout was rejected. */
static int stack_layout_fail(char *path_copy, char **argv_copy, char **envp_copy,
                             void *main_base, size_t main_span, void *ld_base,
                             size_t ld_span, void *stack_mem, size_t stack_sz,
                             void *guest_vec, size_t guest_vec_sz) {
    if (guest_vec && guest_vec != MAP_FAILED) xunmap(guest_vec, guest_vec_sz);
    if (stack_mem && stack_mem != MAP_FAILED) munmap(stack_mem, stack_sz);
    if (ld_base && ld_span) munmap(ld_base, ld_span);
    if (main_base && main_span) munmap(main_base, main_span);
    free_str_mmap(path_copy);
    free_strv(argv_copy);
    free_strv(envp_copy);
    return -E2BIG;
}

int starshell_elf_load_and_exec(const char *elf_path,
                                int argc,
                                char *const argv[],
                                char *const envp[]) {
    /* Defense in depth: even if a caller bypassed the shim's exec wrappers
       (clearenv, hand-built envp, direct loader use), restore the runtime
       baseline before resolving the interpreter and building the guest env. */
    if (starshell_env_merge) {
        char **merged = starshell_env_merge(envp ? envp : environ);
        if (merged) envp = (char *const *)merged;
    }
    /* Snapshot the caller's argv/envp/path before load_elf_image() may clear an
       inherited ET_EXEC image at the guest base (see dup_strv). */
    char *path_copy = dup_str_mmap(elf_path ? elf_path : "");
    int argc_copy = 0;
    int envc_copy = 0;
    char **argv_copy = dup_strv(argv, &argc_copy);
    char **envp_copy = dup_strv(envp, &envc_copy);
    if (path_copy == MAP_FAILED || argc_copy < 0 || envc_copy < 0) {
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return -ENOMEM;
    }
    elf_path = path_copy;
    argv = (char *const *)argv_copy;
    argc = argc_copy;
    envp = (char *const *)envp_copy;

    /* Classify before mapping anything: a pure static ELF is handed to the
       emulator, which maps the image itself, so the loader must not map (and
       then throw away) a full copy first.  Besides saving the image I/O this
       keeps a static ET_EXEC from temporarily replacing the inherited low
       address range before the emulator takes over. */
    int static_only = elf_detect_static(elf_path);
    if (static_only < 0) {
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return static_only;
    }
    if (static_only > 0) {
        int qemu_rc = dispatch_static_emulator(elf_path, argc, argv, envp);
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return qemu_rc;
    }

    starshell_elf_info_t main_info = {0};
    char interp[PATH_MAX] = {0};
    void *main_base = NULL;
    size_t main_span = 0;
    int rc = load_elf_image(elf_path, &main_info, interp, sizeof(interp), &main_base, &main_span);
    if (rc != 0) {
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return rc;
    }

    uintptr_t jump_entry = main_info.entry;
    uintptr_t interp_base = 0;
    void *ld_base = NULL;
    size_t ld_span = 0;
    if (interp[0] == '\0') {
        /* Defensive fallback: elf_detect_static() already routed pure static
           images, but the file could have been replaced between the probe and
           the full load.  Drop the validation mapping so the emulator can map
           the image itself. */
        if (main_base && main_span) munmap(main_base, main_span);
        main_base = NULL;
        main_span = 0;
        int qemu_rc = dispatch_static_emulator(elf_path, argc, argv, envp);
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return qemu_rc;
    } else {
        char resolved_interp[PATH_MAX] = {0};
        const char *interp_to_load = interp;
        const char *base = strrchr(interp, '/');
        base = base ? base + 1 : interp;
        const char *glibc_dir = env_lookup(envp, "STARSHELL_GLIBC_DIR=");
        if (!glibc_dir || !*glibc_dir) glibc_dir = getenv("STARSHELL_GLIBC_DIR");
        if (strcmp(base, "ld-linux-aarch64.so.1") == 0 && glibc_dir && *glibc_dir) {
            snprintf(resolved_interp, sizeof(resolved_interp), "%s/ld-linux-aarch64.so.1", glibc_dir);
            if (syscall(SYS_faccessat, AT_FDCWD, resolved_interp, R_OK, 0) == 0) {
                interp_to_load = resolved_interp;
            }
        }
        /* Use the raw syscall: the guest shim interposes access()/stat() and would otherwise
           report the sysroot-rebased path as accessible, skipping the prefix below. */
        if (interp_to_load == interp && interp[0] == '/' &&
            syscall(SYS_faccessat, AT_FDCWD, interp, R_OK, 0) != 0) {
            const char *sysroot = env_lookup(envp, "STARSHELL_SYSROOT=");
            if (!sysroot) sysroot = getenv("STARSHELL_SYSROOT");
            if (!sysroot || !*sysroot) {
                dprintf(STDERR_FILENO,
                        "[elfloader] interp %s missing and STARSHELL_SYSROOT unset for %s\n",
                        interp, elf_path);
                if (main_base && main_span) munmap(main_base, main_span);
                free_str_mmap(path_copy);
                free_strv(argv_copy);
                free_strv(envp_copy);
                return -ENOENT;
            }
            snprintf(resolved_interp, sizeof(resolved_interp), "%s%s", sysroot, interp);
            interp_to_load = resolved_interp;
        }
        starshell_elf_info_t interp_info = {0};
        rc = load_elf_image(interp_to_load, &interp_info, NULL, 0, &ld_base, &ld_span);
        if (rc != 0) {
            dprintf(STDERR_FILENO, "[elfloader] interp load %s rc=%d errno=%d\n",
                    interp_to_load, rc, errno);
            if (main_base && main_span) munmap(main_base, main_span);
            free_str_mmap(path_copy);
            free_strv(argv_copy);
            free_strv(envp_copy);
            return rc;
        }
        jump_entry = interp_info.entry;
        interp_base = interp_info.load_bias;
    }

    /* Runtimes such as Node/V8 assume the kernel default (8 MB) main stack. */
    size_t stack_sz = 8 * 1024 * 1024;
    void *stack_mem = mmap(NULL, stack_sz, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack_mem == MAP_FAILED) {
        int err = errno;
        if (ld_base && ld_span) munmap(ld_base, ld_span);
        if (main_base && main_span) munmap(main_base, main_span);
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return -err;
    }

    uintptr_t sp = ((uintptr_t)stack_mem + stack_sz) & ~15UL;
    uint8_t random_bytes[16] = {0};
    ssize_t rnd_got = syscall(SYS_getrandom, random_bytes, sizeof(random_bytes), 0);
    if (rnd_got != (ssize_t)sizeof(random_bytes)) {
        /* Fallback entropy if SYS_getrandom is unavailable/interrupted */
        uint64_t seed = ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)stack_mem ^ 0x9e3779b97f4a7c15ULL;
        for (size_t i = 0; i < sizeof(random_bytes); i++) {
            seed ^= seed >> 12;
            seed ^= seed << 25;
            seed ^= seed >> 27;
            random_bytes[i] = (uint8_t)((seed * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
    sp -= sizeof(random_bytes);
    uintptr_t random_ptr = sp;
    memcpy((void *)random_ptr, random_bytes, sizeof(random_bytes));

    int envc = 0;
    if (envp) {
        while (envp[envc]) envc++;
    }

    char self_exe_env[PATH_MAX + 32];
    const char *guest_execfn = elf_path;
    {
        const char *sysroot = env_lookup(envp, "STARSHELL_SYSROOT=");
        if (!sysroot || !*sysroot) sysroot = getenv("STARSHELL_SYSROOT");
        if (sysroot && *sysroot) {
            size_t slen = strlen(sysroot);
            if (strncmp(elf_path, sysroot, slen) == 0 && elf_path[slen] == '/') {
                guest_execfn = elf_path + slen;
            }
        }
        const char *execfn_env = env_lookup(envp, "STARSHELL_EXECFN=");
        if (execfn_env && *execfn_env) guest_execfn = execfn_env;
        snprintf(self_exe_env, sizeof(self_exe_env), "STARSHELL_SELF_EXE=%s", guest_execfn);
    }
    int has_self_exe = 0;
    for (int i = 0; i < envc; i++) {
        if (strncmp(envp[i], "STARSHELL_SELF_EXE=", 19) == 0) {
            has_self_exe = 1;
            break;
        }
    }
    int out_envc = envc + (has_self_exe ? 0 : 1);

    /* Like the kernel's execve(), copy the argv/env/execfn strings onto the guest stack
       in ascending contiguous order: some runtimes (libuv's uv_setup_args, the
       classic process-title trick) assume argv[0]..argv[n-1] occupy one writable
       span, which is not true when the pointers refer to the parent process. */
    size_t str_area = strlen(guest_execfn) + 1;
    int str_overflow = 0;
    for (int i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
    }
    for (int i = 0; i < envc; i++) {
        const char *e = (strncmp(envp[i], "STARSHELL_SELF_EXE=", 19) == 0) ? self_exe_env : envp[i];
        size_t len = strlen(e) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
    }
    if (!has_self_exe) {
        size_t len = strlen(self_exe_env) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
    }

    /* Validate the complete stack footprint before moving sp: string area,
       pointer slots, auxv and the 16 random bytes, with a 64 KiB red zone so
       the guest can never start with a stack that immediately overflows. */
    size_t ptr_slots = 0;
    size_t stack_need = 0;
    int need_overflow = str_overflow;
    if (!need_overflow &&
        (__builtin_add_overflow((size_t)argc, (size_t)out_envc, &ptr_slots) ||
         __builtin_add_overflow(ptr_slots, 3, &ptr_slots) ||
         __builtin_mul_overflow(ptr_slots, sizeof(uintptr_t), &stack_need) ||
         __builtin_add_overflow(stack_need, sizeof(uintptr_t) * 34, &stack_need) ||
         __builtin_add_overflow(stack_need, str_area, &stack_need) ||
         __builtin_add_overflow(stack_need, sizeof(random_bytes), &stack_need)))
      need_overflow = 1;
    {
        size_t stack_left = (size_t)((uintptr_t)sp - (uintptr_t)stack_mem);
        if (need_overflow || stack_need > stack_left ||
            stack_left - stack_need < 65536) {
            return stack_layout_fail(path_copy, argv_copy, envp_copy,
                                     main_base, main_span, ld_base, ld_span,
                                     stack_mem, stack_sz, NULL, 0);
        }
    }
    sp -= str_area;
    char *str_cursor = (char *)sp;
    uintptr_t *guest_argv = (uintptr_t *)xmap(sizeof(uintptr_t) * (size_t)ptr_slots);
    if (guest_argv == MAP_FAILED) {
        (void)stack_layout_fail(path_copy, argv_copy, envp_copy,
                                main_base, main_span, ld_base, ld_span,
                                stack_mem, stack_sz, NULL, 0);
        return -ENOMEM;
    }
    for (int i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]) + 1;
        memcpy(str_cursor, argv[i], len);
        guest_argv[i] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    uintptr_t *guest_envp = guest_argv + argc;
    for (int i = 0; i < envc; i++) {
        const char *e = (strncmp(envp[i], "STARSHELL_SELF_EXE=", 19) == 0) ? self_exe_env : envp[i];
        size_t len = strlen(e) + 1;
        memcpy(str_cursor, e, len);
        guest_envp[i] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    if (!has_self_exe) {
        size_t len = strlen(self_exe_env) + 1;
        memcpy(str_cursor, self_exe_env, len);
        guest_envp[envc] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    size_t execfn_len = strlen(guest_execfn) + 1;
    memcpy(str_cursor, guest_execfn, execfn_len);
    uintptr_t guest_execfn_ptr = (uintptr_t)str_cursor;
    str_cursor += execfn_len;
    envc = out_envc;

    /* Push auxv, envp, argv, argc onto guest stack */
    uintptr_t auxv[] = {
        AT_PHDR,   main_info.phdr,
        AT_PHENT,  main_info.phent,
        AT_PHNUM,  main_info.phnum,
        AT_PAGESZ, PAGE_SZ,
        AT_CLKTCK, (uintptr_t)sysconf(_SC_CLK_TCK),
        AT_HWCAP,  (uintptr_t)getauxval(AT_HWCAP),
        AT_HWCAP2, (uintptr_t)getauxval(AT_HWCAP2),
        AT_BASE,   interp_base,
        AT_ENTRY,  main_info.entry,
        AT_RANDOM, random_ptr,
        AT_EXECFN, guest_execfn_ptr,
        AT_UID,    (uintptr_t)getuid(),
        AT_EUID,   (uintptr_t)geteuid(),
        AT_GID,    (uintptr_t)getgid(),
        AT_EGID,   (uintptr_t)getegid(),
        AT_SECURE, 0,
        AT_NULL,   0,
    };

    /* The validation above reserved sizeof(uintptr_t) * 34 for this table. */
    _Static_assert(sizeof(auxv) == sizeof(uintptr_t) * 34, "auxv size changed");
    sp = (sp - ptr_slots * sizeof(uintptr_t) - sizeof(auxv)) & ~15UL;

    uintptr_t *slot = (uintptr_t *)sp;
    *slot++ = (uintptr_t)argc;
    for (int i = 0; i < argc; i++) {
        *slot++ = guest_argv[i];
    }
    *slot++ = 0;
    for (int i = 0; i < envc; i++) {
        *slot++ = guest_envp[i];
    }
    *slot++ = 0;
    memcpy((void *)slot, auxv, sizeof(auxv));
    /* The guest stack now owns every pointer; drop the temporary vector.
       Without this each successful exec leaked one anonymous page. */
    xunmap(guest_argv, sizeof(uintptr_t) * (size_t)ptr_slots);
    for (int i = 0; envp && envp[i]; i++) {
        if (strncmp(envp[i], "STARSHELL_CRASH_DBG=", 20) == 0 && envp[i][20] != '0') {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_sigaction = crash_dbg_handler;
            sa.sa_flags = SA_SIGINFO;
            sigaction(SIGILL, &sa, NULL);
            sigaction(SIGSEGV, &sa, NULL);
            sigaction(SIGBUS, &sa, NULL);
        }
        if (strncmp(envp[i], "STARSHELL_ELF_DBG=", 18) == 0) {
            dprintf(STDERR_FILENO, "[elfloader] %s sp=%p argc=%d envc=%d last_env=%s uid=%d/%d\n",
                    elf_path, (void *)sp, argc, envc, envc > 0 ? envp[envc - 1] : "(none)",
                    (int)getuid(), (int)geteuid());
            break;
        }
    }

    /* The guest stack now owns its argv/env strings; drop the snapshots. */
    free_str_mmap(path_copy);
    free_strv(argv_copy);
    free_strv(envp_copy);

    /* Emulate kernel execve() FD_CLOEXEC cleanup so parent pipes (e.g. git start_command) see EOF.
       Raw getdents64 instead of opendir/readdir: opendir() mallocs, and the ET_EXEC collision
       above may have unmapped the low host heap, so no libc allocator calls are allowed here. */
    {
        int dfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            int to_close[1024];
            int nclose = 0;
            char dbuf[4096];
            long nread;
            while ((nread = syscall(SYS_getdents64, dfd, dbuf, sizeof(dbuf))) > 0) {
                long off = 0;
                while (off < nread) {
                    struct starshell_dirent64 {
                        uint64_t d_ino;
                        int64_t d_off;
                        unsigned short d_reclen;
                        unsigned char d_type;
                        char d_name[];
                    } __attribute__((packed));
                    struct starshell_dirent64 *de = (struct starshell_dirent64 *)(dbuf + off);
                    if (de->d_reclen < 1 || off + (long)de->d_reclen > nread) break;
                    if (de->d_name[0] >= '0' && de->d_name[0] <= '9') {
                        int fd = atoi(de->d_name);
                        if (fd >= 3 && fd != dfd && nclose < 1024) {
                            int fl = fcntl(fd, F_GETFD);
                            if (fl >= 0 && (fl & FD_CLOEXEC)) to_close[nclose++] = fd;
                        }
                    }
                    off += (long)de->d_reclen;
                }
            }
            close(dfd);
            for (int i = 0; i < nclose; i++) close(to_close[i]);
        } else {
            for (int fd = 3; fd < 1024; fd++) {
                int fl = fcntl(fd, F_GETFD);
                if (fl >= 0 && (fl & FD_CLOEXEC)) close(fd);
            }
        }
    }

    /* Emulate the kernel execve() signal reset so host/parent handlers don't
       run under guest TLS.  See starshell_reset_signal_state_for_exec(): the
       raw rt_sigaction path is required inside a posix_spawn child. */
    starshell_reset_signal_state_for_exec();

    /* Open the sandbox JIT toggle once before entering guest code and keep it on;
       toggling it off breaks concurrent JIT threads (e.g. V8 BaselineBatchCompiler). */
    prctl(PR_SET_JIT, 0, 0, 0, 0);
    starshell_guest_switch(jump_entry, sp);
}
