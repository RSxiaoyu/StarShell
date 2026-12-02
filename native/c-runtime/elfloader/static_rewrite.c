/* StarShell `svc #0` rewriter (freestanding, zero-libc).
 *
 * Rewrites `svc #0` in executable ELF segments (at load time or dynamically on
 * mmap/mprotect) into `b <nearby stub>`, where each 64-byte stub spills
 * x16/x17/x18/x30 and branches to starshell_static_gate_entry().
 */
#define _GNU_SOURCE
#include "static_rewrite.h"
#include "static_gate.h"
#include "elfloader.h"
#include "freestanding.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>

#if !defined(__aarch64__)

int starshell_static_rewrite(int fd, const Elf64_Ehdr *ehdr,
                             const Elf64_Phdr *phdrs, uintptr_t load_bias,
                             uintptr_t min_vaddr, uintptr_t max_vaddr,
                             void *mapped_base, size_t mapped_span) {
    (void)fd; (void)ehdr; (void)phdrs; (void)load_bias; (void)min_vaddr;
    (void)max_vaddr; (void)mapped_base; (void)mapped_span;
    return 0;
}

int starshell_rewrite_range(uintptr_t start, uintptr_t end) {
    (void)start; (void)end;
    return 0;
}

int starshell_rewrite_range_cached(int fd, off_t file_off,
                                   uintptr_t start, size_t len) {
    (void)fd; (void)file_off; (void)start; (void)len;
    return 0;
}

void starshell_rewrite_on_munmap(uintptr_t start, uintptr_t end) {
    (void)start; (void)end;
}

void starshell_static_rewrite_set_sysroot(const char *sysroot) {
    (void)sysroot;
}

#else

#define SVC0_INSN        0xd4000001u
#define STUB_SLOT        64u
#define STUB_CHUNK_HI    16384u
#define STUB_CHUNK_LO    4096u
#define MAX_CHUNKS       256u
#define MAX_DYN_CHUNKS   2048u
#define MAX_EXEC_RANGES  64u
#define MAX_SVC_SITES    262144u
#define MAX_MAPS_CACHE   8192u
#define BR_LIMIT         ((int64_t)128 * 1024 * 1024 - 65536)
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
    size_t size;
    unsigned cap;
    unsigned used;
};

struct dyn_chunk_rec {
    uintptr_t base;
    size_t size;
    uintptr_t owner_start;
    uintptr_t owner_end;
};

struct maps_region {
    uintptr_t lo;
    uintptr_t hi;
    int is_appspawn_resv;
};

struct maps_cache {
    struct maps_region *regions;
    unsigned count;
    int loaded;
};

struct site_stub {
    uintptr_t site;
    uintptr_t stub;
};

static volatile int g_dyn_chunk_lock;
static struct dyn_chunk_rec g_dyn_chunks[MAX_DYN_CHUNKS];

static inline void dyn_lock(void) {
    while (__atomic_exchange_n(&g_dyn_chunk_lock, 1, __ATOMIC_ACQUIRE) != 0) {}
}

static inline void dyn_unlock(void) {
    __atomic_store_n(&g_dyn_chunk_lock, 0, __ATOMIC_RELEASE);
}

static long sr_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    return ss_syscall6(SYS_mmap, (long)addr, (long)len, (long)prot,
                       (long)flags, (long)fd, (long)off);
}

static int sr_mprotect(void *addr, size_t len, int prot) {
    return (int)ss_syscall3(SYS_mprotect, (long)addr, (long)len, (long)prot);
}

static void sr_munmap(void *addr, size_t len) {
    (void)ss_syscall2(SYS_munmap, (long)addr, (long)len);
}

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

static int chunk_overlaps_image(uintptr_t hint, size_t chunk_sz,
                                uintptr_t image_lo, uintptr_t image_hi) {
    return hint < image_hi && hint + chunk_sz > image_lo;
}

static int parse_maps_line_full(const char *line, uintptr_t *lo_out,
                                uintptr_t *hi_out, int *is_prot_none_anon) {
    uintptr_t lo = 0, hi = 0;
    const char *p = line;
    while (*p && *p != '-') {
        unsigned d = (*p >= '0' && *p <= '9') ? (unsigned)(*p - '0')
                   : (*p >= 'a' && *p <= 'f') ? (unsigned)(*p - 'a' + 10)
                   : (*p >= 'A' && *p <= 'F') ? (unsigned)(*p - 'A' + 10) : 16u;
        if (d >= 16u) return 0;
        lo = (lo << 4) | d;
        p++;
    }
    if (*p != '-') return 0;
    p++;
    while (*p && *p != ' ') {
        unsigned d = (*p >= '0' && *p <= '9') ? (unsigned)(*p - '0')
                   : (*p >= 'a' && *p <= 'f') ? (unsigned)(*p - 'a' + 10)
                   : (*p >= 'A' && *p <= 'F') ? (unsigned)(*p - 'A' + 10) : 16u;
        if (d >= 16u) return 0;
        hi = (hi << 4) | d;
        p++;
    }
    if (hi <= lo || *p != ' ') return 0;
    while (*p == ' ') p++;
    /* Only unmapped-backing PROT_NONE (---p) reservations may be carved. */
    int prot_ok = (p[0] == '-' && p[1] == '-' && p[2] == '-' &&
                   p[3] == 'p' && p[4] == ' ');
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    unsigned long long inode = 0;
    if (*p < '0' || *p > '9') prot_ok = 0;
    while (*p >= '0' && *p <= '9') {
        inode = inode * 10ULL + (unsigned long long)(*p - '0');
        p++;
    }
    while (*p == ' ') p++;
    int no_path = (*p == '\0');
    *lo_out = lo;
    *hi_out = hi;
    if (is_prot_none_anon) {
        *is_prot_none_anon = (prot_ok && inode == 0 && no_path &&
                              hi <= (uintptr_t)0x20040000 &&
                              (hi - lo) >= (uintptr_t)(64ULL * 1024 * 1024));
    }
    return 1;
}

static void maps_cache_load(struct maps_cache *mc) {
    if (mc->loaded) return;
    mc->loaded = 1;
    mc->count = 0;
    long rmem = sr_mmap(NULL, (size_t)MAX_MAPS_CACHE * sizeof(struct maps_region),
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss_sys_err(rmem)) {
        mc->regions = NULL;
        return;
    }
    mc->regions = (struct maps_region *)rmem;
    long fd = ss_syscall4(SYS_openat, AT_FDCWD, (long)"/proc/self/maps",
                          O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return;

    char buf[4096];
    size_t carry = 0;
    for (;;) {
        long n = ss_syscall3(SYS_read, fd, (long)(buf + carry),
                             (long)(sizeof(buf) - 1 - carry));
        if (n < 0) break;
        size_t len = carry + (size_t)n;
        buf[len] = '\0';
        char *cur = buf;
        char *nl;
        while ((nl = (char *)ss_strchr(cur, '\n')) != NULL) {
            *nl = '\0';
            uintptr_t lo = 0, hi = 0;
            int is_resv = 0;
            if (parse_maps_line_full(cur, &lo, &hi, &is_resv) &&
                mc->count < MAX_MAPS_CACHE) {
                mc->regions[mc->count].lo = lo;
                mc->regions[mc->count].hi = hi;
                mc->regions[mc->count].is_appspawn_resv = is_resv;
                mc->count++;
            }
            cur = nl + 1;
        }
        if (n == 0 || mc->count >= MAX_MAPS_CACHE) break;
        size_t rem = len - (size_t)(cur - buf);
        if (rem >= sizeof(buf) - 1) rem = 0;
        if (rem > 0) ss_memmove(buf, cur, rem);
        carry = rem;
    }
    ss_syscall1(SYS_close, fd);
}

static void maps_cache_free(struct maps_cache *mc) {
    if (mc->regions) {
        sr_munmap(mc->regions, (size_t)MAX_MAPS_CACHE * sizeof(struct maps_region));
        mc->regions = NULL;
    }
}

static int overlaps_chunks(uintptr_t cand, size_t chunk_sz,
                           const struct stub_chunk *chunks, unsigned nchunks) {
    for (unsigned k = 0; k < nchunks; k++) {
        if (cand < chunks[k].base + chunks[k].size &&
            cand + chunk_sz > chunks[k].base) {
            return 1;
        }
    }
    return 0;
}

static long scan_maps_for_chunk(uintptr_t site, size_t chunk_sz,
                                uintptr_t image_lo, uintptr_t image_hi,
                                const struct stub_chunk *chunks, unsigned nchunks,
                                struct maps_cache *mc, int allow_resv_carve) {
    maps_cache_load(mc);
    if (!mc->regions || mc->count == 0) return -ENOMEM;

    int64_t win_lo = (int64_t)site - CHUNK_NEAR_LIMIT;
    if (win_lo < 65536) win_lo = 65536;
    uintptr_t uwin_lo = ((uintptr_t)win_lo + 4095u) & ~(uintptr_t)4095u;
    uintptr_t uwin_hi = (uintptr_t)((int64_t)site + CHUNK_NEAR_LIMIT);

    uintptr_t prev_end = 65536u;
    for (unsigned i = 0; i < mc->count; i++) {
        uintptr_t lo = mc->regions[i].lo;
        uintptr_t hi = mc->regions[i].hi;
        if (!allow_resv_carve) {
            uintptr_t hole_lo = prev_end > uwin_lo ? prev_end : uwin_lo;
            hole_lo = (hole_lo + 4095u) & ~(uintptr_t)4095u;
            uintptr_t hole_hi = lo < uwin_hi ? lo : uwin_hi;
            for (uintptr_t cand = hole_lo;
                 cand + chunk_sz <= hole_hi && cand + chunk_sz > cand;
                 cand += chunk_sz) {
                if (chunk_overlaps_image(cand, chunk_sz, image_lo, image_hi)) continue;
                if (overlaps_chunks(cand, chunk_sz, chunks, nchunks)) continue;
                long m = sr_mmap((void *)cand, chunk_sz, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                                 -1, 0);
                if (!ss_sys_err(m)) return m;
                if (m != -EEXIST) break;
            }
        } else if (mc->regions[i].is_appspawn_resv) {
            uintptr_t vma_lo = lo > uwin_lo ? lo : uwin_lo;
            vma_lo = (vma_lo + 4095u) & ~(uintptr_t)4095u;
            uintptr_t vma_hi = hi < uwin_hi ? hi : uwin_hi;
            for (uintptr_t cand = vma_lo;
                 cand + chunk_sz <= vma_hi && cand + chunk_sz > cand;
                 cand += chunk_sz) {
                if (chunk_overlaps_image(cand, chunk_sz, image_lo, image_hi)) continue;
                if (overlaps_chunks(cand, chunk_sz, chunks, nchunks)) continue;
                long m = sr_mmap((void *)cand, chunk_sz, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                                 -1, 0);
                if (!ss_sys_err(m)) return m;
            }
        }
        if (hi > prev_end) prev_end = hi;
        if (prev_end >= uwin_hi) break;
    }
    return -ENOMEM;
}

static long alloc_chunk_near(uintptr_t site, uintptr_t image_lo, uintptr_t image_hi,
                             const struct stub_chunk *chunks, unsigned nchunks,
                             struct maps_cache *mc, size_t *out_size) {
    static const int deltas_mb[] = {
        8, -8, 16, -16, 24, -24, 32, -32, 48, -48,
        64, -64, 80, -80, 96, -96, 112, -112
    };
    size_t pref = (site >= (uintptr_t)0x20000000) ? STUB_CHUNK_HI : STUB_CHUNK_LO;
    for (unsigned i = 0; i < sizeof(deltas_mb) / sizeof(deltas_mb[0]); i++) {
        int64_t want = (int64_t)site + (int64_t)deltas_mb[i] * 1024 * 1024;
        if (want < 65536) continue;
        uintptr_t hint = (uintptr_t)want & ~(uintptr_t)(2 * 1024 * 1024 - 1);
        if (chunk_overlaps_image(hint, pref, image_lo, image_hi)) continue;
        long m = sr_mmap((void *)hint, pref, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (ss_sys_err(m)) continue;
        if (abs64((int64_t)m - (int64_t)site) <= CHUNK_NEAR_LIMIT) {
            *out_size = pref;
            return m;
        }
        sr_munmap((void *)m, pref);
    }

    if (pref == STUB_CHUNK_HI) {
        long m = scan_maps_for_chunk(site, STUB_CHUNK_HI, image_lo, image_hi,
                                     chunks, nchunks, mc, 0);
        if (!ss_sys_err(m)) { *out_size = STUB_CHUNK_HI; return m; }
    }
    long m = scan_maps_for_chunk(site, STUB_CHUNK_LO, image_lo, image_hi,
                                 chunks, nchunks, mc, 0);
    if (!ss_sys_err(m)) { *out_size = STUB_CHUNK_LO; return m; }
    /* Refresh /proc/self/maps before carving a PROT_NONE reservation. */
    maps_cache_free(mc);
    mc->loaded = 0;
    m = scan_maps_for_chunk(site, STUB_CHUNK_LO, image_lo, image_hi,
                            chunks, nchunks, mc, 1);
    if (!ss_sys_err(m)) { *out_size = STUB_CHUNK_LO; return m; }
    return -ENOMEM;
}

static int collect_section_ranges(int fd, const Elf64_Ehdr *ehdr,
                                  uintptr_t load_bias, uintptr_t min_vaddr,
                                  uintptr_t max_vaddr, struct exec_range *out,
                                  unsigned *nout) {
    struct stat st;
    if (ss_syscall2(SYS_fstat, (long)fd, (long)&st) != 0 || st.st_size <= 0) return -1;
    uint64_t file_size = (uint64_t)st.st_size;
    if (ehdr->e_shentsize != sizeof(Elf64_Shdr) || ehdr->e_shnum == 0 ||
        ehdr->e_shnum > 4096 || ehdr->e_shoff == 0) {
        return -1;
    }
    uint64_t bytes = (uint64_t)ehdr->e_shnum * sizeof(Elf64_Shdr);
    if (ehdr->e_shoff > file_size || bytes > file_size - ehdr->e_shoff) return -1;
    long smem = sr_mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss_sys_err(smem)) return -1;
    Elf64_Shdr *shdrs = (Elf64_Shdr *)smem;
    if (ss_syscall4(SYS_pread64, (long)fd, (long)shdrs, (long)bytes, (long)ehdr->e_shoff) !=
        (long)bytes) {
        sr_munmap(shdrs, (size_t)bytes);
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
    sr_munmap(shdrs, (size_t)bytes);
    *nout = n;
    return n > 0 ? 0 : -1;
}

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

static int is_sigreturn_svc(uintptr_t site, uintptr_t range_start) {
    if (site < range_start + 4) return 0;
    uint32_t prev = *(volatile uint32_t *)(site - 4);
    /* mov x8, #139 (0xd2801168) or mov w8, #139 (0x52801168). */
    return prev == 0xd2801168u || prev == 0x52801168u;
}

#define SVC_CACHE_MAGIC  0x53564333u

struct svc_cache_hdr {
    uint32_t magic;
    uint32_t checksum;
    uint32_t count;
    uint32_t _pad;
    uint64_t dev;
    uint64_t ino;
    int64_t  mtime_sec;
    int64_t  mtime_nsec;
    int64_t  size;
    uint64_t file_off;
    uint64_t range_len;
};

static uint32_t svc_cache_checksum(const struct svc_cache_hdr *hdr,
                                   const uint64_t *offs, unsigned count) {
    uint32_t h = 2166136261u;
    const uint8_t *hb = (const uint8_t *)hdr;
    for (size_t i = 0; i < sizeof(*hdr); i++) {
        /* Skip checksum field (bytes 4..7) */
        if (i >= 4 && i < 8) continue;
        h ^= hb[i];
        h *= 16777619u;
    }
    const uint8_t *ob = (const uint8_t *)offs;
    size_t obytes = (size_t)count * sizeof(uint64_t);
    for (size_t i = 0; i < obytes; i++) {
        h ^= ob[i];
        h *= 16777619u;
    }
    return h;
}

static char g_rewrite_sysroot[PATH_MAX];

void starshell_static_rewrite_set_sysroot(const char *sysroot) {
    if (!sysroot || !*sysroot) return;
    size_t len = ss_strlen(sysroot);
    if (len >= sizeof(g_rewrite_sysroot)) return;
    ss_memcpy(g_rewrite_sysroot, sysroot, len + 1);
}

static int svc_cache_build_path(char *out, size_t cap, const struct stat *st,
                                uint64_t file_off, uint64_t range_len) {
    if (!g_rewrite_sysroot[0]) return -1;
    size_t slen = ss_strlen(g_rewrite_sysroot);
    size_t p = 0;
    /* Store cache in host-private <filesDir>/tmp/ rather than guest-writable sysroot/tmp/. */
    const char *suffix = "/sysroot";
    size_t suflen = 8;
    if (slen > suflen &&
        ss_memcmp(g_rewrite_sysroot + slen - suflen, suffix, suflen) == 0) {
        size_t base_len = slen - suflen;
        if (base_len >= cap) return -1;
        ss_memcpy(out, g_rewrite_sysroot, base_len);
        p = base_len;
    } else {
        ss_buf_append(out, cap, &p, g_rewrite_sysroot);
    }
    ss_buf_append(out, cap, &p, "/tmp/.svc_cache_");
    ss_buf_append_hex(out, cap, &p, (unsigned long)st->st_dev);
    ss_buf_append(out, cap, &p, "_");
    ss_buf_append_hex(out, cap, &p, (unsigned long)st->st_ino);
    if (range_len > 0 || file_off > 0) {
        ss_buf_append(out, cap, &p, "_");
        ss_buf_append_hex(out, cap, &p, (unsigned long)file_off);
        ss_buf_append(out, cap, &p, "_");
        ss_buf_append_hex(out, cap, &p, (unsigned long)range_len);
    }
    if (p + 1 >= cap) return -1;
    out[p] = '\0';
    return 0;
}

static int svc_cache_load(const char *path, const struct stat *st,
                          uint64_t file_off, uint64_t range_len,
                          uintptr_t load_bias, uintptr_t image_lo,
                          uintptr_t image_hi, struct site_stub **sites_out,
                          unsigned *count_out) {
    if (image_hi <= image_lo + 4) return -1;
    long fd = ss_syscall4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct svc_cache_hdr hdr;
    long got = ss_syscall3(SYS_read, fd, (long)&hdr, (long)sizeof(hdr));
    if (got != (long)sizeof(hdr) || hdr.magic != SVC_CACHE_MAGIC ||
        hdr.dev != (uint64_t)st->st_dev || hdr.ino != (uint64_t)st->st_ino ||
        hdr.mtime_sec != (int64_t)st->st_mtim.tv_sec ||
        hdr.mtime_nsec != (int64_t)st->st_mtim.tv_nsec ||
        hdr.size != (int64_t)st->st_size ||
        hdr.file_off != file_off || hdr.range_len != range_len ||
        hdr.count > MAX_SVC_SITES) {
        ss_syscall1(SYS_close, fd);
        return -1;
    }
    if (hdr.count == 0) {
        ss_syscall1(SYS_close, fd);
        if (svc_cache_checksum(&hdr, NULL, 0) != hdr.checksum) return -1;
        *sites_out = NULL;
        *count_out = 0;
        return 0;
    }
    size_t obytes = (size_t)hdr.count * sizeof(uint64_t);
    long omem = sr_mmap(NULL, obytes, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss_sys_err(omem)) {
        ss_syscall1(SYS_close, fd);
        return -1;
    }
    uint64_t *offs = (uint64_t *)omem;
    size_t total = 0;
    while (total < obytes) {
        long r = ss_syscall3(SYS_read, fd, (long)((char *)offs + total),
                             (long)(obytes - total));
        if (r <= 0) break;
        total += (size_t)r;
    }
    ss_syscall1(SYS_close, fd);
    if (total != obytes || svc_cache_checksum(&hdr, offs, hdr.count) != hdr.checksum) {
        sr_munmap(offs, obytes);
        return -1;
    }
    long smem = sr_mmap(NULL, (size_t)hdr.count * sizeof(struct site_stub),
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss_sys_err(smem)) {
        sr_munmap(offs, obytes);
        return -1;
    }
    struct site_stub *sites = (struct site_stub *)smem;
    for (unsigned i = 0; i < hdr.count; i++) {
        uint64_t off = offs[i];
        uintptr_t site = 0;
        if ((off & 3u) != 0 ||
            __builtin_add_overflow(load_bias, (uintptr_t)off, &site) ||
            site < image_lo || site > image_hi - 4 ||
            *(volatile uint32_t *)site != SVC0_INSN) {
            sr_munmap(sites, (size_t)hdr.count * sizeof(struct site_stub));
            sr_munmap(offs, obytes);
            return -1;
        }
        sites[i].site = site;
        sites[i].stub = 0;
    }
    sr_munmap(offs, obytes);
    *sites_out = sites;
    *count_out = hdr.count;
    return 0;
}

static void svc_cache_save(const char *path, const struct stat *st,
                           uint64_t file_off, uint64_t range_len,
                           uintptr_t load_bias, const struct site_stub *sites,
                           unsigned count) {
    char tmp[PATH_MAX];
    size_t p = 0;
    ss_buf_append(tmp, sizeof(tmp), &p, path);
    ss_buf_append(tmp, sizeof(tmp), &p, ".tmp.");
    ss_buf_append_dec(tmp, sizeof(tmp), &p, ss_syscall0(SYS_getpid));
    ss_buf_append(tmp, sizeof(tmp), &p, ".");
    ss_buf_append_dec(tmp, sizeof(tmp), &p, ss_syscall0(SYS_gettid));
    if (p + 1 >= sizeof(tmp)) return;
    tmp[p] = '\0';

    uint64_t *offs = NULL;
    size_t obytes = 0;
    if (count > 0) {
        obytes = (size_t)count * sizeof(uint64_t);
        long omem = sr_mmap(NULL, obytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ss_sys_err(omem)) return;
        offs = (uint64_t *)omem;
        for (unsigned i = 0; i < count; i++) {
            offs[i] = (uint64_t)(sites[i].site - load_bias);
        }
    }

    struct svc_cache_hdr hdr = {
        .magic = SVC_CACHE_MAGIC,
        .checksum = 0,
        .count = count,
        ._pad = 0,
        .dev = (uint64_t)st->st_dev,
        .ino = (uint64_t)st->st_ino,
        .mtime_sec = (int64_t)st->st_mtim.tv_sec,
        .mtime_nsec = (int64_t)st->st_mtim.tv_nsec,
        .size = (int64_t)st->st_size,
        .file_off = file_off,
        .range_len = range_len,
    };
    hdr.checksum = svc_cache_checksum(&hdr, offs, count);

    long fd = ss_syscall4(SYS_openat, AT_FDCWD, (long)tmp,
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (offs) sr_munmap(offs, obytes);
        return;
    }
    long wr = ss_syscall3(SYS_write, fd, (long)&hdr, (long)sizeof(hdr));
    int ok = (wr == (long)sizeof(hdr));
    if (ok && count > 0) {
        size_t total = 0;
        while (total < obytes) {
            long w = ss_syscall3(SYS_write, fd, (long)((const char *)offs + total),
                                 (long)(obytes - total));
            if (w <= 0) { ok = 0; break; }
            total += (size_t)w;
        }
    }
    if (offs) sr_munmap(offs, obytes);
    ss_syscall1(SYS_close, fd);
    if (ok) {
        ss_syscall4(SYS_renameat, AT_FDCWD, (long)tmp, AT_FDCWD, (long)path);
    } else {
        ss_syscall3(SYS_unlinkat, AT_FDCWD, (long)tmp, 0);
    }
}

static int rewrite_sites_internal(struct site_stub *sites, unsigned n,
                                  const struct exec_range *ranges, unsigned nranges,
                                  uintptr_t image_lo, uintptr_t image_hi,
                                  int track_dyn, uintptr_t dyn_lo, uintptr_t dyn_hi) {

    struct stub_chunk chunks[MAX_CHUNKS];
    unsigned nchunks = 0;
    struct maps_cache mc = {NULL, 0, 0};
    int rc = 0;
    for (unsigned i = 0; i < n && rc == 0; i++) {
        uintptr_t site = sites[i].site;
        struct stub_chunk *chunk = NULL;
        for (unsigned k = 0; k < nchunks; k++) {
            if (chunks[k].used >= chunks[k].cap) continue;
            if (abs64((int64_t)site - (int64_t)chunks[k].base) <= CHUNK_NEAR_LIMIT) {
                chunk = &chunks[k];
                break;
            }
        }
        if (!chunk) {
            if (nchunks >= MAX_CHUNKS) { rc = -ENOMEM; break; }
            size_t csz = 0;
            long m = alloc_chunk_near(site, image_lo, image_hi, chunks, nchunks, &mc, &csz);
            if (ss_sys_err(m)) {
                rc = (int)m;
                break;
            }
            chunks[nchunks].base = (uintptr_t)m;
            chunks[nchunks].size = csz;
            chunks[nchunks].cap = (unsigned)(csz / STUB_SLOT);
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
        ss_syscall5(SYS_prctl, PR_SET_JIT, 0, 0, 0, 0);
        for (unsigned k = 0; k < nchunks; k++) {
            size_t len = (size_t)chunks[k].used * STUB_SLOT;
            int mrc = sr_mprotect((void *)chunks[k].base, len, PROT_READ | PROT_EXEC);
            if (mrc != 0) {
                rc = mrc;
                break;
            }
        }
    }
    if (rc == 0) {
        for (unsigned i = 0; i < n; i++) {
            int64_t off = (int64_t)sites[i].stub - (int64_t)sites[i].site;
            *(volatile uint32_t *)sites[i].site = enc_b(off);
        }
        if (nranges > 0) {
            for (unsigned i = 0; i < nranges; i++) {
                starshell_flush_icache(ranges[i].start, ranges[i].end - ranges[i].start);
            }
        } else {
            for (unsigned i = 0; i < n; i++) {
                starshell_flush_icache(sites[i].site, 4);
            }
        }
        if (track_dyn) {
            dyn_lock();
            for (unsigned k = 0; k < nchunks; k++) {
                for (unsigned d = 0; d < MAX_DYN_CHUNKS; d++) {
                    if (g_dyn_chunks[d].base == 0) {
                        g_dyn_chunks[d].base = chunks[k].base;
                        g_dyn_chunks[d].size = chunks[k].size;
                        g_dyn_chunks[d].owner_start = dyn_lo;
                        g_dyn_chunks[d].owner_end = dyn_hi;
                        break;
                    }
                }
            }
            dyn_unlock();
        }
    }
    if (rc != 0) {
        for (unsigned k = 0; k < nchunks; k++) sr_munmap((void *)chunks[k].base, chunks[k].size);
    }
    maps_cache_free(&mc);
    sr_munmap(sites, (size_t)n * sizeof(struct site_stub));
    return rc == 0 ? (int)n : rc;
}

static int rewrite_ranges_internal(const struct exec_range *ranges, unsigned nranges,
                                   uintptr_t image_lo, uintptr_t image_hi,
                                   int track_dyn, uintptr_t dyn_lo, uintptr_t dyn_hi,
                                   struct site_stub **sites_out, unsigned *n_out) {
    unsigned count = 0;
    for (unsigned i = 0; i < nranges; i++) {
        uintptr_t p = (ranges[i].start + 3u) & ~(uintptr_t)3u;
        for (; p + 4 <= ranges[i].end; p += 4) {
            if (*(volatile uint32_t *)p == SVC0_INSN &&
                !is_sigreturn_svc(p, ranges[i].start)) {
                count++;
            }
        }
    }
    if (count == 0) {
        if (sites_out) *sites_out = NULL;
        if (n_out) *n_out = 0;
        return 0;
    }
    if (count > MAX_SVC_SITES) return -ENOEXEC;

    long smem = sr_mmap(NULL, (size_t)count * sizeof(struct site_stub),
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss_sys_err(smem)) return (int)smem;
    struct site_stub *sites = (struct site_stub *)smem;
    unsigned n = 0;
    for (unsigned i = 0; i < nranges; i++) {
        uintptr_t p = (ranges[i].start + 3u) & ~(uintptr_t)3u;
        for (; p + 4 <= ranges[i].end; p += 4) {
            if (*(volatile uint32_t *)p == SVC0_INSN &&
                !is_sigreturn_svc(p, ranges[i].start)) {
                sites[n].site = p;
                sites[n].stub = 0;
                n++;
            }
        }
    }
    if (sites_out && n_out) {
        *sites_out = sites;
        *n_out = n;
        return 0;
    }
    return rewrite_sites_internal(sites, n, ranges, nranges,
                                  image_lo, image_hi, track_dyn, dyn_lo, dyn_hi);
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

    struct stat st;
    int have_stat = (ss_syscall2(SYS_fstat, (long)fd, (long)&st) == 0);
    char cache_path[PATH_MAX];
    int have_cache_path = (have_stat &&
        svc_cache_build_path(cache_path, sizeof(cache_path), &st, 0, 0) == 0);

    struct site_stub *cached_sites = NULL;
    unsigned cached_n = 0;
    if (have_cache_path &&
        svc_cache_load(cache_path, &st, 0, 0, load_bias, image_lo, image_hi,
                       &cached_sites, &cached_n) == 0) {
        if (cached_n == 0) return 0;
        return rewrite_sites_internal(cached_sites, cached_n, NULL, 0,
                                      image_lo, image_hi, 1, image_lo, image_hi);
    }

    struct exec_range ranges[MAX_EXEC_RANGES];
    unsigned nranges = 0;
    if (collect_section_ranges(fd, ehdr, load_bias, min_vaddr, max_vaddr,
                               ranges, &nranges) != 0) {
        nranges = collect_segment_ranges(ehdr, phdrs, load_bias, ranges);
    }
    if (nranges == 0) return 0;
    sort_ranges(ranges, nranges);

    if (have_cache_path) {
        struct site_stub *sites = NULL;
        unsigned n = 0;
        int scan_rc = rewrite_ranges_internal(ranges, nranges, image_lo, image_hi,
                                              1, image_lo, image_hi, &sites, &n);
        if (scan_rc < 0) return scan_rc;
        svc_cache_save(cache_path, &st, 0, 0, load_bias, sites, n);
        if (n == 0) return 0;
        return rewrite_sites_internal(sites, n, ranges, nranges,
                                      image_lo, image_hi, 1, image_lo, image_hi);
    }
    return rewrite_ranges_internal(ranges, nranges, image_lo, image_hi,
                                   1, image_lo, image_hi, NULL, NULL);
}

int starshell_rewrite_range(uintptr_t start, uintptr_t end) {
    if (end <= start || (end - start) < 4) return 0;
    struct exec_range r = { start, end };
    return rewrite_ranges_internal(&r, 1, start, end, 1, start, end, NULL, NULL);
}

int starshell_rewrite_range_cached(int fd, off_t file_off,
                                   uintptr_t start, size_t len) {
    if (len < 4) return 0;
    uintptr_t end = start + len;
    if (end <= start) return -EINVAL;
    if (fd < 0 || file_off < 0) {
        return starshell_rewrite_range(start, end);
    }

    struct stat st;
    int have_stat = (ss_syscall2(SYS_fstat, (long)fd, (long)&st) == 0);
    char cache_path[PATH_MAX];
    int have_cache_path = (have_stat &&
        svc_cache_build_path(cache_path, sizeof(cache_path), &st,
                             (uint64_t)file_off, (uint64_t)len) == 0);

    struct site_stub *cached_sites = NULL;
    unsigned cached_n = 0;
    if (have_cache_path &&
        svc_cache_load(cache_path, &st, (uint64_t)file_off, (uint64_t)len,
                       start, start, end, &cached_sites, &cached_n) == 0) {
        if (cached_n == 0) return 0;
        return rewrite_sites_internal(cached_sites, cached_n, NULL, 0,
                                      start, end, 1, start, end);
    }

    struct exec_range r = { start, end };
    if (have_cache_path) {
        struct site_stub *sites = NULL;
        unsigned n = 0;
        int scan_rc = rewrite_ranges_internal(&r, 1, start, end,
                                              1, start, end, &sites, &n);
        if (scan_rc < 0) return scan_rc;
        svc_cache_save(cache_path, &st, (uint64_t)file_off, (uint64_t)len,
                       start, sites, n);
        if (n == 0) return 0;
        return rewrite_sites_internal(sites, n, &r, 1, start, end, 1, start, end);
    }
    return rewrite_ranges_internal(&r, 1, start, end, 1, start, end, NULL, NULL);
}

void starshell_rewrite_on_munmap(uintptr_t start, uintptr_t end) {
    if (end <= start) return;
    dyn_lock();
    for (unsigned d = 0; d < MAX_DYN_CHUNKS; d++) {
        if (g_dyn_chunks[d].base == 0) continue;
        uintptr_t o_lo = g_dyn_chunks[d].owner_start;
        uintptr_t o_hi = g_dyn_chunks[d].owner_end;
        if (end <= o_lo || start >= o_hi) continue;
        if (start <= o_lo && end >= o_hi) {
            sr_munmap((void *)g_dyn_chunks[d].base, g_dyn_chunks[d].size);
            g_dyn_chunks[d].base = 0;
            g_dyn_chunks[d].size = 0;
            g_dyn_chunks[d].owner_start = 0;
            g_dyn_chunks[d].owner_end = 0;
        } else if (start <= o_lo && end > o_lo) {
            g_dyn_chunks[d].owner_start = end;
        } else if (start < o_hi && end >= o_hi) {
            g_dyn_chunks[d].owner_end = start;
        }
    }
    dyn_unlock();
}

#endif /* __aarch64__ */
