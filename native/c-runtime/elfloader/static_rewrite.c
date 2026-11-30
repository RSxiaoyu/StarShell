/* StarShell static-ELF `svc #0` rewriter (experiment exp/static-svc-rewrite).
 *
 * Route B: keep the kernel ABI, move syscalls into the userspace gate by
 * patching the guest's own executable pages at load time.  A pure static ELF
 * has no PT_INTERP, so there is no ld.so to redirect; every syscall is a raw
 * `svc #0` in the image.  For each site we emit a 64-byte stub within
 * +/-128 MiB (the `b` range) and replace the 4-byte svc with `b <stub>`.
 *
 * Stub layout (all branches PC-relative, no register is clobbered before its
 * original value is spilled, so x1-x18/x29/x30/sp/NZCV survive exactly):
 *
 *   +0x00 stp x16, x17, [sp,#-64]!      spill the four scratch regs 64 bytes
 *                                        below sp (Go's clone wrapper uses
 *                                        [sp-32,sp) for child arguments)
 *   +0x04 stp x18, x30, [sp,#16]
 *   +0x08 adr x17, +40                  -> normal restore entry (+0x30)
 *   +0x0c movz x16, #gate_lo            absolute address of the assembly
 *   +0x10 movk x16, #gate_hi            gate entry (any 48-bit address;
 *   +0x14 movk x16, #gate_hi2           `b` cannot reach it from a guest
 *   +0x18 movk x16, #gate_hi3           image, so an indirect branch is
 *   +0x1c br x16                        used after the spill)
 *   +0x20 CLONE_VM child restore: ldp x16,x17; ldp x18,x30; mov sp,x1; b site+4
 *   +0x30 normal restore:         ldp x16,x17; ldp x18,x30; add sp,#64; b site+4
 *
 * The gate entry returns to the restore entry with sp = G (the guest frame
 * base); the restore entry is the only code that reloads the four spilled
 * registers and the PC-relative branch back to site+4 needs no scratch.
 */
#define _GNU_SOURCE
#include "static_rewrite.h"
#include "static_gate.h"
#include "elfloader.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>

#if !defined(__aarch64__)

int starshell_static_rewrite(int fd, const Elf64_Ehdr *ehdr,
                             const Elf64_Phdr *phdrs, uintptr_t load_bias,
                             uintptr_t min_vaddr, uintptr_t max_vaddr,
                             void *mapped_base, size_t mapped_span) {
    (void)fd; (void)ehdr; (void)phdrs; (void)load_bias; (void)min_vaddr;
    (void)max_vaddr; (void)mapped_base; (void)mapped_span;
    return 0;
}

#else

#define SVC0_INSN       0xd4000001u
#define STUB_SLOT       64u
#define STUB_CHUNK      65536u
#define STUBS_PER_CHUNK (STUB_CHUNK / STUB_SLOT)
#define MAX_CHUNKS      64u
#define MAX_EXEC_RANGES 64u
#define MAX_SVC_SITES   262144u
#define BR_LIMIT        ((int64_t)128 * 1024 * 1024 - 65536)
#define CHUNK_NEAR_LIMIT ((int64_t)120 * 1024 * 1024)
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef PR_SET_JIT
#define PR_SET_JIT 0x6a6974L
#endif

struct exec_range {
    uintptr_t start;
    uintptr_t end;
};

struct stub_chunk {
    uintptr_t base;
    unsigned used;
};

struct site_stub {
    uintptr_t site;
    uintptr_t stub;
};

/* ---- AArch64 instruction encoders (verified against llvm-mc) ----------- */
static uint32_t enc_stp_pre64(unsigned rt, unsigned rt2, unsigned rn, int off) {
    uint32_t imm7 = (uint32_t)(off / 8) & 0x7fu;
    return 0xa9800000u | (imm7 << 15) | ((rt2 & 0x1fu) << 10) | ((rn & 0x1fu) << 5) | (rt & 0x1fu);
}
static uint32_t enc_stp_off64(unsigned rt, unsigned rt2, unsigned rn, int off) {
    uint32_t imm7 = (uint32_t)(off / 8) & 0x7fu;
    return 0xa9000000u | (imm7 << 15) | ((rt2 & 0x1fu) << 10) | ((rn & 0x1fu) << 5) | (rt & 0x1fu);
}
static uint32_t enc_ldp_off64(unsigned rt, unsigned rt2, unsigned rn, int off) {
    uint32_t imm7 = (uint32_t)(off / 8) & 0x7fu;
    return 0xa9400000u | (imm7 << 15) | ((rt2 & 0x1fu) << 10) | ((rn & 0x1fu) << 5) | (rt & 0x1fu);
}
static uint32_t enc_adr(unsigned rd, int32_t off) {
    uint32_t imm = (uint32_t)off & 0x1fffffu;
    uint32_t immlo = imm & 3u;
    uint32_t immhi = (imm >> 2) & 0x7ffffu;
    return 0x10000000u | (immlo << 29) | (immhi << 5) | (rd & 0x1fu);
}
static uint32_t enc_movz(unsigned rd, uint32_t imm16) {
    return 0xd2800000u | ((imm16 & 0xffffu) << 5) | (rd & 0x1fu);
}
static uint32_t enc_movk(unsigned rd, uint32_t imm16, unsigned hw) {
    return 0xf2800000u | ((hw & 3u) << 21) | ((imm16 & 0xffffu) << 5) | (rd & 0x1fu);
}
static uint32_t enc_br(unsigned rn) {
    return 0xd61f0000u | ((rn & 0x1fu) << 5);
}
static uint32_t enc_mov_sp_from(unsigned rn) {
    return 0x91000000u | ((rn & 0x1fu) << 5) | 31u;
}
static uint32_t enc_add_sp(uint32_t imm12) {
    return 0x91000000u | ((imm12 & 0xfffu) << 10) | (31u << 5) | 31u;
}
static uint32_t enc_b(int64_t byte_off) {
    return 0x14000000u | (((uint32_t)(byte_off >> 2)) & 0x03ffffffu);
}

static int64_t abs64(int64_t v) { return v < 0 ? -v : v; }

static void build_stub(uintptr_t stub, uintptr_t site, uintptr_t gate) {
    uint32_t *p = (uint32_t *)stub;
    /* Spill 64 bytes below sp: the 32 bytes immediately below sp are a de-facto
     * red zone that Go's clone wrapper deliberately uses ([stk-8..stk-32]);
     * staying below it keeps the syscall invisible to that pattern. */
    p[0] = enc_stp_pre64(16, 17, 31, -64);
    p[1] = enc_stp_off64(18, 30, 31, 16);
    p[2] = enc_adr(17, 48 - 8);
    p[3] = enc_movz(16, (uint32_t)(gate & 0xffffu));
    p[4] = enc_movk(16, (uint32_t)((gate >> 16) & 0xffffu), 1);
    p[5] = enc_movk(16, (uint32_t)((gate >> 32) & 0xffffu), 2);
    p[6] = enc_movk(16, (uint32_t)((gate >> 48) & 0xffffu), 3);
    p[7] = enc_br(16);
    /* CLONE_VM child restore (offset 0x20): sp must become the child stack. */
    p[8] = enc_ldp_off64(16, 17, 31, 0);
    p[9] = enc_ldp_off64(18, 30, 31, 16);
    p[10] = enc_mov_sp_from(1);
    p[11] = enc_b((int64_t)(site + 4) - (int64_t)(stub + 44));
    /* Normal restore (offset 0x30). */
    p[12] = enc_ldp_off64(16, 17, 31, 0);
    p[13] = enc_ldp_off64(18, 30, 31, 16);
    p[14] = enc_add_sp(64);
    p[15] = enc_b((int64_t)(site + 4) - (int64_t)(stub + 60));
}

/* Diagnostics only: dump the head of /proc/self/maps with raw syscalls so the
 * loader can see which low-address mappings block a nearby stub chunk. */
static void dump_maps_head(void) {
    long fd = syscall(SYS_openat, -100 /* AT_FDCWD */, "/proc/self/maps",
                      0 /* O_RDONLY */, 0);
    if (fd < 0) { dprintf(STDERR_FILENO, "[static_gate] maps open errno=%d\n", errno); return; }
    char buf[4096];
    long n = syscall(SYS_read, fd, buf, sizeof(buf) - 1);
    syscall(SYS_close, fd);
    if (n > 0) { buf[n] = '\0'; dprintf(STDERR_FILENO, "[static_gate] maps:\n%s\n", buf); }
}

static int chunk_overlaps_image(uintptr_t hint, uintptr_t image_lo, uintptr_t image_hi) {
    return hint < image_hi && hint + STUB_CHUNK > image_lo;
}

/* Place a 64 KiB stub chunk within `b` range of `site`.  Three strategies,
 * in order of safety:
 *  1. honoured mmap hints  -- works for static-PIE images mapped high (near
 *     the sandbox mmap base, where hints are respected);
 *  2. MAP_FIXED_NOREPLACE over a 2 MiB grid -- guarantees no existing mapping
 *     is replaced; used when hints are ignored (e.g. HarmonyOS forces hints
 *     below its mmap base up to 0x20040000) but a hole exists;
 *  3. MAP_FIXED carve -- low-address ET_EXEC images (Go links at 0x10000) sit
 *     inside an app-spawn anonymous VMA that covers the whole low VA; after
 *     the loader has already replaced part of it with the guest image, the
 *     guest has no use for the remaining range, so a 64 KiB slot is carved
 *     out of it.  The image range is always excluded. */
static void *alloc_chunk_near(uintptr_t site, uintptr_t image_lo, uintptr_t image_hi) {
    static const int deltas_mb[] = {
        8, -8, 16, -16, 24, -24, 32, -32, 48, -48,
        64, -64, 80, -80, 96, -96, 112, -112
    };
    for (unsigned i = 0; i < sizeof(deltas_mb) / sizeof(deltas_mb[0]); i++) {
        int64_t want = (int64_t)site + (int64_t)deltas_mb[i] * 1024 * 1024;
        if (want < 65536) continue;
        uintptr_t hint = (uintptr_t)want & ~(uintptr_t)(2 * 1024 * 1024 - 1);
        if (chunk_overlaps_image(hint, image_lo, image_hi)) continue;
        void *m = mmap((void *)hint, STUB_CHUNK, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m == MAP_FAILED) continue;
        if (abs64((int64_t)(uintptr_t)m - (int64_t)site) <= CHUNK_NEAR_LIMIT) return m;
        munmap(m, STUB_CHUNK);
    }

    const int64_t step = 2 * 1024 * 1024;
    for (int pass = 0; pass < 2; pass++) {
        int extra = (pass == 0) ? MAP_FIXED_NOREPLACE : MAP_FIXED;
        for (int64_t d = step; d <= CHUNK_NEAR_LIMIT; d += step) {
            for (int dir = 0; dir < 2; dir++) {
                int64_t want = (int64_t)site + (dir ? -d : d);
                if (want < 65536) continue;
                uintptr_t hint = (uintptr_t)want & ~(uintptr_t)(step - 1);
                if (chunk_overlaps_image(hint, image_lo, image_hi)) continue;
                if (abs64((int64_t)hint - (int64_t)site) > CHUNK_NEAR_LIMIT) continue;
                /* Never force-replace anything at or above the sandbox mmap base:
                 * that is where the guest loader/libs live in a dynamic parent. */
                if (pass == 1 && hint + STUB_CHUNK >= (uintptr_t)0x20000000) continue;
                void *m = mmap((void *)hint, STUB_CHUNK, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | extra,
                               -1, 0);
                if (m != MAP_FAILED) {
                    dprintf(STDERR_FILENO,
                            "[static_gate] stub chunk %s hint=%p -> %p\n",
                            pass == 0 ? "noreplace" : "carve",
                            (void *)hint, m);
                    return m;
                }
            }
        }

    }
    return MAP_FAILED;
}

static void *map_zeroed(size_t bytes) {
    return mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

/* Section-header based discovery: only SHF_ALLOC|SHF_EXECINSTR PROGBITS
 * sections are scanned, so merged .rodata inside an R E PT_LOAD cannot be
 * mistaken for code.  Returns 0 and fills ranges. */
static int collect_section_ranges(int fd, const Elf64_Ehdr *ehdr,
                                  uintptr_t load_bias, uintptr_t min_vaddr,
                                  uintptr_t max_vaddr, struct exec_range *out,
                                  unsigned *nout) {
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) return -1;
    uint64_t file_size = (uint64_t)st.st_size;
    if (ehdr->e_shentsize != sizeof(Elf64_Shdr) || ehdr->e_shnum == 0 ||
        ehdr->e_shnum > 4096 || ehdr->e_shoff == 0) {
        return -1;
    }
    uint64_t bytes = (uint64_t)ehdr->e_shnum * sizeof(Elf64_Shdr);
    if (ehdr->e_shoff > file_size || bytes > file_size - ehdr->e_shoff) return -1;
    Elf64_Shdr *shdrs = (Elf64_Shdr *)map_zeroed((size_t)bytes);
    if (shdrs == MAP_FAILED) return -1;
    if (pread(fd, shdrs, (size_t)bytes, (off_t)ehdr->e_shoff) != (ssize_t)bytes) {
        munmap(shdrs, (size_t)bytes);
        return -1;
    }
    uintptr_t lo = load_bias + min_vaddr;
    uintptr_t hi = load_bias + max_vaddr;
    unsigned n = 0;
    for (unsigned i = 0; i < ehdr->e_shnum; i++) {
        const Elf64_Shdr *sh = &shdrs[i];
        if (sh->sh_type != SHT_PROGBITS) continue;
        if ((sh->sh_flags & (SHF_ALLOC | SHF_EXECINSTR)) !=
            (SHF_ALLOC | SHF_EXECINSTR)) {
            continue;
        }
        if (sh->sh_size < 4) continue;
        if (sh->sh_addr > (uint64_t)UINTPTR_MAX - load_bias) continue;
        uintptr_t start = load_bias + (uintptr_t)sh->sh_addr;
        uintptr_t end = start + (uintptr_t)sh->sh_size;
        if (end < start) continue;
        if (start < lo || end > hi) continue;
        if (n < MAX_EXEC_RANGES) {
            out[n].start = start;
            out[n].end = end;
            n++;
        }
    }
    munmap(shdrs, (size_t)bytes);
    *nout = n;
    return n > 0 ? 0 : -1;
}

/* Fallback for stripped images with no usable section headers. */
static unsigned collect_segment_ranges(const Elf64_Ehdr *ehdr,
                                       const Elf64_Phdr *phdrs,
                                       uintptr_t load_bias,
                                       struct exec_range *out) {
    unsigned n = 0;
    for (unsigned i = 0; i < ehdr->e_phnum && n < MAX_EXEC_RANGES; i++) {
        const Elf64_Phdr *ph = &phdrs[i];
        if (ph->p_type != PT_LOAD || (ph->p_flags & PF_X) == 0) continue;
        if (ph->p_filesz < 4) continue;
        uintptr_t start = load_bias + (uintptr_t)ph->p_vaddr;
        uintptr_t end = start + (uintptr_t)ph->p_filesz;
        if (end < start) continue;
        out[n].start = start;
        out[n].end = end;
        n++;
    }
    return n;
}

static void sort_ranges(struct exec_range *r, unsigned n) {
    for (unsigned i = 1; i < n; i++) {
        struct exec_range key = r[i];
        unsigned j = i;
        while (j > 0 && r[j - 1].start > key.start) {
            r[j] = r[j - 1];
            j--;
        }
        r[j] = key;
    }
}

int starshell_static_rewrite(int fd, const Elf64_Ehdr *ehdr,
                             const Elf64_Phdr *phdrs, uintptr_t load_bias,
                             uintptr_t min_vaddr, uintptr_t max_vaddr,
                             void *mapped_base, size_t mapped_span) {
    (void)mapped_base;
    (void)mapped_span;
    if (!ehdr || !phdrs || fd < 0) return -EINVAL;
    uintptr_t image_lo = load_bias + min_vaddr;
    uintptr_t image_hi = load_bias + max_vaddr;
    struct exec_range ranges[MAX_EXEC_RANGES];
    unsigned nranges = 0;
    if (collect_section_ranges(fd, ehdr, load_bias, min_vaddr, max_vaddr,
                               ranges, &nranges) != 0) {
        nranges = collect_segment_ranges(ehdr, phdrs, load_bias, ranges);
    }
    if (nranges == 0) return 0;
    sort_ranges(ranges, nranges);

    unsigned count = 0;
    for (unsigned i = 0; i < nranges; i++) {
        uintptr_t p = (ranges[i].start + 3u) & ~(uintptr_t)3u;
        for (; p + 4 <= ranges[i].end; p += 4) {
            if (*(volatile uint32_t *)p == SVC0_INSN) count++;
        }
    }
    if (count == 0) return 0;
    if (count > MAX_SVC_SITES) return -ENOEXEC;

    struct site_stub *sites = (struct site_stub *)map_zeroed(
        (size_t)count * sizeof(struct site_stub));
    if (sites == MAP_FAILED) return -ENOMEM;
    unsigned n = 0;
    for (unsigned i = 0; i < nranges; i++) {
        uintptr_t p = (ranges[i].start + 3u) & ~(uintptr_t)3u;
        for (; p + 4 <= ranges[i].end; p += 4) {
            if (*(volatile uint32_t *)p == SVC0_INSN) {
                sites[n].site = p;
                sites[n].stub = 0;
                n++;
            }
        }
    }

    struct stub_chunk chunks[MAX_CHUNKS];
    unsigned nchunks = 0;
    int rc = 0;
    /* Allocate every stub first: nothing in the guest image is modified until
     * the whole plan is known to fit, so a failure can still abort the exec. */
    for (unsigned i = 0; i < n && rc == 0; i++) {
        uintptr_t site = sites[i].site;
        struct stub_chunk *chunk = NULL;
        for (unsigned k = 0; k < nchunks; k++) {
            if (chunks[k].used >= STUBS_PER_CHUNK) continue;
            if (abs64((int64_t)site - (int64_t)chunks[k].base) <= CHUNK_NEAR_LIMIT) {
                chunk = &chunks[k];
                break;
            }
        }
        if (!chunk) {
            if (nchunks >= MAX_CHUNKS) { rc = -ENOMEM; break; }
            void *m = alloc_chunk_near(site, image_lo, image_hi);
            if (m == MAP_FAILED) {
                dprintf(STDERR_FILENO, "[static_gate] stub chunk alloc failed site=%p errno=%d\n",
                        (void *)site, errno);
                dump_maps_head();
                rc = -ENOMEM;
                break;
            }
            chunks[nchunks].base = (uintptr_t)m;
            chunks[nchunks].used = 0;
            chunk = &chunks[nchunks++];
        }
        uintptr_t stub = chunk->base + (uintptr_t)chunk->used * STUB_SLOT;
        chunk->used++;
        if (abs64((int64_t)stub - (int64_t)site) > BR_LIMIT) { rc = -ERANGE; break; }
        sites[i].stub = stub;
    }
    if (rc == 0) {
        uintptr_t gate = (uintptr_t)&starshell_static_gate_entry;
        for (unsigned i = 0; i < n; i++) build_stub(sites[i].stub, sites[i].site, gate);
        for (unsigned k = 0; k < nchunks; k++) {
            size_t len = (size_t)chunks[k].used * STUB_SLOT;
            starshell_flush_icache(chunks[k].base, len);
        }
        syscall(SYS_prctl, PR_SET_JIT, 0, 0, 0, 0);
        for (unsigned k = 0; k < nchunks; k++) {
            size_t len = (size_t)chunks[k].used * STUB_SLOT;
            if (mprotect((void *)chunks[k].base, len, PROT_READ | PROT_EXEC) != 0) {
                rc = -errno;
                break;
            }
        }
    }
    if (rc == 0) {
        /* Point of no return: patch the guest image. */
        for (unsigned i = 0; i < n; i++) {
            int64_t off = (int64_t)sites[i].stub - (int64_t)sites[i].site;
            *(volatile uint32_t *)sites[i].site = enc_b(off);
        }
        for (unsigned i = 0; i < nranges; i++) {
            starshell_flush_icache(ranges[i].start, ranges[i].end - ranges[i].start);
        }
    }
    if (rc != 0) {
        for (unsigned k = 0; k < nchunks; k++) munmap((void *)chunks[k].base, STUB_CHUNK);
    }
    munmap(sites, (size_t)count * sizeof(struct site_stub));
    return rc == 0 ? (int)n : rc;
}

#endif /* __aarch64__ */
