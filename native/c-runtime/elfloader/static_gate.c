/* StarShell static-ELF syscall gate (experiment exp/static-svc-rewrite).
 *
 * Pure static ELF images contain no PT_INTERP, so they never load the patched
 * glibc whose Single-Gate virtualises syscalls.  The loader rewrites every
 * executable-section `svc #0` into a branch to a nearby stub; the stub spills
 * x16/x17/x18/x30 to the guest stack, loads the absolute address of
 * starshell_static_gate_entry (+ the stub's restore entry) and branches there.
 * The assembly entry saves the full guest GPR/NZCV state on a private gate
 * stack and calls __starshell_syscall_gate() -- the exact same C gate that the
 * patched glibc uses -- so path mapping, sidecars, umask, virtual uid/gid,
 * openat2/rseq/clone3 translation and close_range semantics are shared.
 *
 * This translation unit is compiled into both the app process (term-bridge,
 * for the first session exec) and libfs_shim_glibc.so (so a dynamic guest can
 * exec a static binary).  It must stay free of malloc/printf/tls/locks: the
 * only things it may call are raw syscalls (inside the gate), mmap for the
 * pool, and the ELF loader on an execve hook.
 */
#define _GNU_SOURCE
#include "static_gate.h"
#include "elfloader.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__aarch64__)

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#endif

/* The glibc Single-Gate source is written against glibc internals.  Map those
 * onto plain C for this standalone copy. */
#define IS_IN(x) 0
#define hidden_def(x)

/* The gate reads the guest environment through this pointer; the loader points
 * it at the guest-stack envp of the process being entered. */
__attribute__((visibility("hidden"))) char **starshell_static_environ;
#define __environ starshell_static_environ

static inline long ss_syscall0(long nr) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0");
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long ss_syscall1(long nr, long a0) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long ss_syscall2(long nr, long a0, long a1) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return x0;
}
static inline long ss_syscall3(long nr, long a0, long a1, long a2) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static inline long ss_syscall4(long nr, long a0, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static inline long ss_syscall5(long nr, long a0, long a1, long a2, long a3, long a4) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
}
static inline long ss_syscall6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

#define SS_CAT2(a, b) a##b
#define SS_CAT(a, b) SS_CAT2(a, b)
#define INTERNAL_SYSCALL_RAW_SVC(nr, nargs, ...) SS_CAT(ss_syscall, nargs)(nr, ##__VA_ARGS__)

/* Rename the two symbols that would otherwise collide with the copies inside
 * the patched glibc (the guest's libc.so.6 is loaded alongside this shim). */
#define __starshell_syscall_gate starshell_static_gate_impl
#define __starshell_register_hooks starshell_static_register_hooks

/* The gate must not touch NEON: the assembly entry saves GPRs/NZCV only, and a
 * syscall is architecturally transparent.  The NDK build compiles this file
 * with -mgeneral-regs-only.  The zig cross build (glibc guest shim) cannot pass
 * that flag on its clang (the feature is rejected), so its flags add
 * -fno-vectorize -fno-slp-vectorize -fno-builtin-memcpy -fno-builtin-memset;
 * the only vector code left is a dead struct copy in the unused
 * __starshell_register_hooks helper.  Keep that in sync if zig is upgraded. */
#pragma GCC visibility push(hidden)
long starshell_static_gate_impl(long nr, long a0, long a1, long a2, long a3, long a4, long a5);
#include "../../../scripts/glibc-ohos/starshell_gate.c"
#pragma GCC visibility pop

/* Optional per-call trace (STARSHELL_STATIC_GATE_TRACE=1): one compact line
 * per syscall written with a raw write(2).  Debug-only scaffolding for the
 * experiment; the fast path costs one call plus a cached flag test. */
static int g_gate_trace = -1;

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
    if (g_gate_trace) {
        const uint64_t *f = (const uint64_t *)frame;
        uintptr_t g3 = f ? (uintptr_t)f[28] : 0;      /* GF_G = 224 */
        uintptr_t guest_sp = g3 ? (g3 + 80) : 0;      /* G3 + 16 = G; G + 64 = guest_sp */
        uintptr_t node = f ? (uintptr_t)f[30] : 0;    /* GF_NODE = 240 */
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
        return starshell_static_gate_impl(nr, a0, a1, a2, a3, a4, a5);
    }
    return starshell_static_gate_impl(nr, a0, a1, a2, a3, a4, a5);
}

/* ---- gate stack pool ------------------------------------------------
 * SG_GATE_STACK_SIZE must match the movz #0xfff0 in static_gate_entry.S.
 * Stacks are handed out lock-free (LDAXR/STLXR on the head), so nested
 * gating -- signal handler issuing a syscall while a gate is live -- gets
 * its own stack instead of clobbering the outer frame. */
#define SG_GATE_STACK_SIZE (128 * 1024)
#define SG_GATE_POOL_COUNT 2048
#define SG_GATE_BITMAP_WORDS (SG_GATE_POOL_COUNT / 64)

/* Free gate stacks are tracked as a bitmap: pop = atomic bit clear (LDCLR),
 * push = atomic bit set (LDSET).  Both are ARMv8.1 LSE instructions, so the
 * entry only has to be used when HWCAP_ATOMICS is present (checked below);
 * word/bit manipulation needs at most the four spill-free registers. */
__attribute__((visibility("hidden"))) uint64_t starshell_static_gate_bitmap[SG_GATE_BITMAP_WORDS];
__attribute__((visibility("hidden"))) void *starshell_static_gate_pool_base;

#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1UL << 22)
#endif

static void *g_gate_pool_mem;
static int g_gate_ready;

/* Hooks: execve is always routed through our loader.  The tty hooks only
 * exist when this copy is linked into libfs_shim_glibc.so (a dynamic parent
 * exec'd the static child); in the app process they stay NULL. */
extern long starshell_tty_open_hook(const char *guest_path, int flags, mode_t mode, int *handled) __attribute__((weak));
extern long starshell_tty_ioctl_hook(int fd, unsigned long req, void *arg, int *handled) __attribute__((weak));
extern void starshell_tty_close_hook(int fd) __attribute__((weak));

static long starshell_static_execve_hook(const char *path, char *const argv[],
                                         char *const envp[]);

int starshell_static_gate_init(void) {
    if (g_gate_ready) return 0;
    if (g_hooks_set) return 0;
    /* The bitmap allocator uses ARMv8.1 LSE atomics; without them the static
     * gate cannot hand out per-call stacks safely, so the loader skips the
     * rewrite (static ELFs then run without path virtualisation). */
    if ((getauxval(AT_HWCAP) & HWCAP_ATOMICS) == 0) return -ENOSYS;
    size_t total = (size_t)SG_GATE_POOL_COUNT * (size_t)SG_GATE_STACK_SIZE;
    void *mem = mmap(NULL, total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) return -errno;
    memset(starshell_static_gate_bitmap, 0xff,
           sizeof(starshell_static_gate_bitmap));
    starshell_static_gate_pool_base = mem;
    dprintf(STDERR_FILENO,
            "[gate] init bitmap=%p base=%p w0=%016llx entry=%p\n",
            (void *)starshell_static_gate_bitmap, mem,
            (unsigned long long)starshell_static_gate_bitmap[0],
            (void *)&starshell_static_gate_entry);
    g_gate_pool_mem = mem;
    g_hooks.execve_hook = starshell_static_execve_hook;
    /* TTY emulation hooks are deliberately not installed for static guests:
     * they are glibc-shim state machines, and the static experiment targets
     * file/syscall semantics only.  (A static guest therefore sees a plain fd
     * for stdio, which is what the acceptance binaries need.) */
    __atomic_store_n(&g_hooks_set, 1, __ATOMIC_RELEASE);
    g_gate_ready = 1;
    return 0;
}

void starshell_static_gate_set_env(char *const envp[]) {
    dprintf(STDERR_FILENO, "[gate] set_env ptr=%p setenv=%p entry=%p gatec=%p bitmap=%p w0=%016llx\n",
            (void *)envp, (void *)&starshell_static_gate_set_env,
            (void *)&starshell_static_gate_entry,
            (void *)&starshell_static_gate_c,
            (void *)starshell_static_gate_bitmap,
            (unsigned long long)starshell_static_gate_bitmap[0]);
    starshell_static_environ = (char **)envp;
    /* Drop the cached environment view so the next gate call re-reads it. */
    g_sysroot_len = 0;
    g_glibc_dir_len = 0;
    g_self_exe[0] = '\0';
    g_fake_root = -1;
}

/* execve(2) from a static guest: resolve to the host path (already done by the
 * gate), then reuse the normal ELF loader.  Scripts (!ELF) are reported as
 * -ENOEXEC: the static experiment does not carry a shebang interpreter. */
static long starshell_static_execve_hook(const char *path, char *const argv[],
                                         char *const envp[]) {
    if (!path || !*path) return -ENOENT;
    int argc = 0;
    while (argv && argv[argc]) argc++;
    int rc = starshell_elf_load_and_exec(path, argc, argv, envp);
    return rc < 0 ? rc : -ENOEXEC;
}

#else /* !__aarch64__ */

int starshell_static_gate_init(void) { return -ENOSYS; }
void starshell_static_gate_set_env(char *const envp[]) { (void)envp; }
long starshell_static_gate_c(long nr, long a0, long a1, long a2, long a3,
                             long a4, long a5) {
    (void)nr; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return -ENOSYS;
}

#endif /* __aarch64__ */
