#define _GNU_SOURCE
#include "elfloader.h"
#include "static_gate.h"
#include "static_rewrite.h"
#include "freestanding.h"
#include "qemu_host.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>

#ifndef SYS_getdents64
#if defined(__x86_64__)
#define SYS_getdents64 217
#else
#define SYS_getdents64 61 /* aarch64 __NR_getdents64 */
#endif
#endif

#ifndef PR_SET_JIT
#define PR_SET_JIT 0x6a6974L /* ASCII 'jit' */
#endif
#ifndef AT_CLKTCK
#define AT_CLKTCK 17
#endif
#ifndef AT_HWCAP
#define AT_HWCAP 16
#endif
#ifndef AT_HWCAP2
#define AT_HWCAP2 26
#endif

#define PAGE_SZ 4096UL
#define PAGE_DOWN(x) ((x) & ~(PAGE_SZ - 1))
#define PAGE_UP(x)   (((x) + PAGE_SZ - 1) & ~(PAGE_SZ - 1))

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define ELF_MAX_PHDRS      1024u
#define ELF_MAX_LOAD_SEGS  64u
#define ELF_MAX_LOAD_SPAN  (1024UL * 1024UL * 1024UL) /* 1 GiB of virtual span */

void starshell_flush_icache(uintptr_t start, size_t len) {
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
    size_t key_len = ss_strlen(key);
    for (int i = 0; envp[i]; i++) {
        if (ss_strncmp(envp[i], key, key_len) == 0) return envp[i] + key_len;
    }
    return NULL;
}

static void el_log_str_rc(const char *prefix, const char *s, long rc) {
    char b[512];
    size_t p = 0;
    ss_buf_append(b, sizeof(b), &p, prefix);
    if (s) ss_buf_append(b, sizeof(b), &p, s);
    ss_buf_append(b, sizeof(b), &p, " rc=");
    ss_buf_append_dec(b, sizeof(b), &p, rc);
    ss_buf_append(b, sizeof(b), &p, "\n");
    ss_write_fd(2, b, p);
}

static void *xmap(size_t bytes) {
    long r = ss_syscall6(SYS_mmap, 0, (long)bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ss_sys_err(r) ? MAP_FAILED : (void *)r;
}

static void xunmap(void *p, size_t bytes) {
    if (p && p != MAP_FAILED) (void)ss_syscall2(SYS_munmap, (long)p, (long)bytes);
}

static long el_mmap_raw(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    return ss_syscall6(SYS_mmap, (long)addr, (long)len, (long)prot,
                       (long)flags, (long)fd, (long)off);
}

static int el_mprotect(void *addr, size_t len, int prot) {
    return (int)ss_syscall3(SYS_mprotect, (long)addr, (long)len, (long)prot);
}

static long el_pread(int fd, void *buf, size_t len, off_t off) {
    return ss_syscall4(SYS_pread64, (long)fd, (long)buf, (long)len, (long)off);
}

static void el_close(int fd) {
    (void)ss_syscall1(SYS_close, (long)fd);
}

/* Resolve a guest-absolute path (like /lib/ld-linux-aarch64.so.1) inside
 * sysroot, following .starshell_sym sidecars component-by-component. */
static int el_resolve_guest_path(const char *sysroot, const char *guest_path,
                                 char *out, size_t out_cap) {
    if (!sysroot || !*sysroot || !guest_path || guest_path[0] != '/') return -EINVAL;
    char cur[PATH_MAX];
    size_t slen = ss_strlen(sysroot);
    if (slen >= sizeof(cur)) return -ENAMETOOLONG;
    ss_memcpy(cur, sysroot, slen);
    cur[slen] = '\0';

    char rel[PATH_MAX];
    size_t rlen = ss_strlen(guest_path);
    if (rlen >= sizeof(rel)) return -ENAMETOOLONG;
    ss_memcpy(rel, guest_path, rlen + 1);

    int depth = 0;
    const char *p = rel;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t seglen = (size_t)(p - seg);
        if (seglen == 1 && seg[0] == '.') continue;
        if (seglen == 2 && seg[0] == '.' && seg[1] == '.') {
            while (slen > ss_strlen(sysroot) && cur[slen - 1] != '/') slen--;
            if (slen > ss_strlen(sysroot) && cur[slen - 1] == '/') slen--;
            cur[slen] = '\0';
            continue;
        }
        if (slen + 1 + seglen >= sizeof(cur)) return -ENAMETOOLONG;
        cur[slen++] = '/';
        ss_memcpy(cur + slen, seg, seglen);
        slen += seglen;
        cur[slen] = '\0';

        if (ss_syscall4(SYS_faccessat, AT_FDCWD, (long)cur, 0 /* F_OK */, 0) == 0) {
            continue;
        }
        char sym[PATH_MAX];
        if (slen + 14 >= sizeof(sym)) return -ENAMETOOLONG;
        ss_memcpy(sym, cur, slen);
        ss_memcpy(sym + slen, ".starshell_sym", 15);
        long sfd = ss_syscall4(SYS_openat, AT_FDCWD, (long)sym, O_RDONLY | O_CLOEXEC, 0);
        if (sfd < 0) continue;
        char target[PATH_MAX];
        long n = ss_syscall3(SYS_read, sfd, (long)target, (long)(sizeof(target) - 1));
        el_close((int)sfd);
        if (n <= 14 || ss_strncmp(target, "STARSHELL_SYM:", 14) != 0) continue;
        while (n > 14 && (target[n - 1] == '\n' || target[n - 1] == '\r' || target[n - 1] == '\0')) n--;
        target[n] = '\0';
        const char *t = target + 14;
        if (++depth > 16) return -ELOOP;

        char next_rel[PATH_MAX];
        size_t np = 0;
        if (t[0] == '/') {
            ss_buf_append(next_rel, sizeof(next_rel), &np, t);
            slen = ss_strlen(sysroot);
            ss_memcpy(cur, sysroot, slen);
            cur[slen] = '\0';
        } else {
            while (slen > ss_strlen(sysroot) && cur[slen - 1] != '/') slen--;
            if (slen > ss_strlen(sysroot) && cur[slen - 1] == '/') slen--;
            cur[slen] = '\0';
            ss_buf_append(next_rel, sizeof(next_rel), &np, t);
        }
        if (*p) ss_buf_append(next_rel, sizeof(next_rel), &np, p);
        if (np + 1 >= sizeof(rel)) return -ENAMETOOLONG;
        ss_memcpy(rel, next_rel, np + 1);
        p = rel;
    }
    if (slen + 1 > out_cap) return -ENAMETOOLONG;
    ss_memcpy(out, cur, slen + 1);
    return 0;
}

static int elf_prot_to_mmap(uint32_t p_flags) {
    int prot = 0;
    if (p_flags & PF_R) prot |= PROT_READ;
    if (p_flags & PF_W) prot |= PROT_WRITE;
    if (p_flags & PF_X) prot |= PROT_EXEC;
    return prot;
}

static int elf_range_ok(uint64_t off, uint64_t len, uint64_t limit) {
    return off <= limit && len <= limit - off;
}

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
            if (ph->p_memsz == 0) continue;
            if (ph->p_filesz > ph->p_memsz) return -ENOEXEC;
            if (!elf_range_ok(ph->p_offset, ph->p_filesz, file_size)) return -ENOEXEC;
            if (ph->p_vaddr > (uint64_t)UINTPTR_MAX - ph->p_memsz) return -ENOEXEC;
            if (++load_segs > ELF_MAX_LOAD_SEGS) return -ENOEXEC;
            if ((uintptr_t)ph->p_vaddr < min_vaddr) min_vaddr = (uintptr_t)ph->p_vaddr;
            uintptr_t seg_end = (uintptr_t)(ph->p_vaddr + ph->p_memsz);
            if (seg_end > max_vaddr) max_vaddr = seg_end;
        } else if (ph->p_type == PT_INTERP && interp_path && interp_cap > 0) {
            if (ph->p_filesz == 0 || !elf_range_ok(ph->p_offset, ph->p_filesz, file_size)) {
                return -ENOEXEC;
            }
            size_t len = ph->p_filesz < interp_cap ? (size_t)ph->p_filesz : interp_cap - 1;
            if (el_pread(fd, interp_path, len, (off_t)ph->p_offset) != (long)len) {
                return -ENOEXEC;
            }
            interp_path[len] = '\0';
        }
    }
    if (load_segs == 0 || min_vaddr >= max_vaddr) return -ENOEXEC;
    if (max_vaddr > UINTPTR_MAX - (PAGE_SZ - 1)) return -ENOEXEC;
    if (PAGE_UP(max_vaddr) - PAGE_DOWN(min_vaddr) > (uintptr_t)ELF_MAX_LOAD_SPAN) return -ENOEXEC;
    *out_min_vaddr = min_vaddr;
    *out_max_vaddr = max_vaddr;
    return 0;
}

static unsigned detect_go_static(int fd, const Elf64_Ehdr *ehdr, uint64_t file_size) {
    if (ehdr->e_shentsize != sizeof(Elf64_Shdr) || ehdr->e_shnum == 0 ||
        ehdr->e_shnum > 4096 || ehdr->e_shoff == 0 ||
        ehdr->e_shstrndx >= ehdr->e_shnum) {
        return 0;
    }
    uint64_t sh_bytes = (uint64_t)ehdr->e_shnum * sizeof(Elf64_Shdr);
    if (ehdr->e_shoff > file_size || sh_bytes > file_size - ehdr->e_shoff) return 0;
    Elf64_Shdr *shdrs = (Elf64_Shdr *)xmap((size_t)sh_bytes);
    if (shdrs == MAP_FAILED) return 0;
    unsigned found = 0;
    if (el_pread(fd, shdrs, (size_t)sh_bytes, (off_t)ehdr->e_shoff) == (long)sh_bytes) {
        const Elf64_Shdr *strsh = &shdrs[ehdr->e_shstrndx];
        if (strsh->sh_size > 0 && strsh->sh_size <= 1024 * 1024 &&
            strsh->sh_offset <= file_size &&
            strsh->sh_size <= file_size - strsh->sh_offset) {
            char *strtab = (char *)xmap((size_t)strsh->sh_size);
            if (strtab != MAP_FAILED) {
                if (el_pread(fd, strtab, (size_t)strsh->sh_size, (off_t)strsh->sh_offset) ==
                    (long)strsh->sh_size) {
                    for (uint16_t i = 0; i < ehdr->e_shnum; i++) {
                        uint32_t off = shdrs[i].sh_name;
                        if (off >= strsh->sh_size) continue;
                        size_t max_len = (size_t)(strsh->sh_size - off);
                        const char *name = strtab + off;
                        if (ss_strnlen(name, max_len) == max_len) continue;
                        if (ss_strcmp(name, ".gopclntab") == 0 ||
                            ss_strcmp(name, ".note.go.buildid") == 0) {
                            found = 1;
                            break;
                        }
                    }
                }
                xunmap(strtab, (size_t)strsh->sh_size);
            }
        }
    }
    xunmap(shdrs, (size_t)sh_bytes);
    return found;
}

/* Checks whether every VMA in /proc/self/maps overlapping [req_lo, req_hi) is
 * an anonymous PROT_NONE reservation (---p, inode 0, no path) such as an
 * appspawn guard/reservation region.  Fails closed (returns 0) on any I/O or
 * parse ambiguity or if no overlapping VMA is found. */
static int can_overwrite_exec_range(uintptr_t req_lo, uintptr_t req_hi) {
    if (req_hi <= req_lo) return 0;
    long mfd = ss_syscall4(SYS_openat, AT_FDCWD, (long)"/proc/self/maps",
                           O_RDONLY | O_CLOEXEC, 0);
    if (mfd < 0) return 0;

    char buf[4096];
    size_t have = 0;
    int saw_overlap = 0;
    int ok = 1;

    for (;;) {
        long r = ss_syscall3(SYS_read, mfd, (long)(buf + have),
                             (long)(sizeof(buf) - 1 - have));
        if (r < 0) {
            if (r == -EINTR) continue;
            ok = 0;
            break;
        }
        size_t total = have + (size_t)r;
        buf[total] = '\0';
        size_t pos = 0;

        for (;;) {
            char *nl = NULL;
            for (size_t i = pos; i < total; i++) {
                if (buf[i] == '\n') { nl = &buf[i]; break; }
            }
            if (!nl) {
                if (r == 0 && pos < total) {
                    nl = buf + total;
                } else {
                    break;
                }
            }
            *nl = '\0';
            const char *p = buf + pos;

            uintptr_t vma_lo = 0, vma_hi = 0;
            int d1 = 0, d2 = 0;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                uintptr_t v = (*p >= 'a') ? (uintptr_t)(*p - 'a' + 10)
                            : (*p >= 'A') ? (uintptr_t)(*p - 'A' + 10)
                                          : (uintptr_t)(*p - '0');
                vma_lo = (vma_lo << 4) | v;
                d1 = 1;
                p++;
            }
            if (!d1 || *p != '-') { ok = 0; break; }
            p++;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                uintptr_t v = (*p >= 'a') ? (uintptr_t)(*p - 'a' + 10)
                            : (*p >= 'A') ? (uintptr_t)(*p - 'A' + 10)
                                          : (uintptr_t)(*p - '0');
                vma_hi = (vma_hi << 4) | v;
                d2 = 1;
                p++;
            }
            if (!d2 || *p != ' ') { ok = 0; break; }
            p++;

            if (vma_hi > req_lo && vma_lo < req_hi) {
                saw_overlap = 1;
                int is_none = (p[0] == '-' && p[1] == '-' && p[2] == '-' && p[3] == 'p');
                int is_large_rw = (p[0] == 'r' && p[1] == 'w' && p[2] == '-' && p[3] == 'p' &&
                                   (vma_hi - vma_lo) >= (64UL << 20));
                if ((!is_none && !is_large_rw) || p[4] != ' ') {
                    ok = 0;
                    break;
                }
                p += 5;
                /* Skip offset and dev tokens */
                while (*p == ' ') p++;
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
                /* Inode must be exactly "0" with no trailing pathname */
                if (*p != '0') { ok = 0; break; }
                p++;
                if (*p != '\0' && *p != ' ' && *p != '\t') { ok = 0; break; }
                while (*p == ' ' || *p == '\t') p++;
                if (*p != '\0') { ok = 0; break; }
            }

            if (nl == buf + total) {
                pos = total;
                break;
            }
            pos = (size_t)(nl - buf) + 1;
        }
        if (!ok) break;
        have = total - pos;
        if (have >= sizeof(buf) - 1) { ok = 0; break; }
        if (have > 0 && pos > 0) ss_memcpy(buf, buf + pos, have);
        if (r == 0) break;
    }

    el_close(mfd);
    return (ok && saw_overlap) ? 1 : 0;
}

static int load_elf_image(const char *path,
                          starshell_elf_info_t *out,
                          char *interp_path,
                          size_t interp_cap,
                          void **mapped_base,
                          size_t *mapped_span,
                          int force_rewrite) {
    long fd_raw = ss_syscall4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY | O_CLOEXEC, 0);
    if (fd_raw < 0) {
        el_log_str_rc("[elfloader] open failed: ", path, fd_raw);
        return (int)fd_raw;
    }
    int fd = (int)fd_raw;

    Elf64_Ehdr ehdr;
    if (el_pread(fd, &ehdr, sizeof(ehdr), 0) != (long)sizeof(ehdr)) {
        el_close(fd);
        return -ENOEXEC;
    }
#if defined(__aarch64__)
    const uint16_t expected_machine = EM_AARCH64;
#elif defined(__x86_64__)
    const uint16_t expected_machine = EM_X86_64;
#else
#error "elfloader: unsupported architecture"
#endif
    if (ss_memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
        ehdr.e_ident[EI_VERSION] != EV_CURRENT ||
        ehdr.e_version != EV_CURRENT ||
        ehdr.e_machine != expected_machine) {
        el_close(fd);
        return -ENOEXEC;
    }

    struct stat st;
    if (ss_syscall2(SYS_fstat, (long)fd, (long)&st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_size <= 0) {
        el_close(fd);
        return -ENOEXEC;
    }
    uint64_t file_size = (uint64_t)st.st_size;

    int rc = validate_elf_ehdr(&ehdr, file_size);
    if (rc != 0) {
        el_close(fd);
        return rc;
    }

    size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = xmap(ph_bytes);
    if (phdrs == MAP_FAILED) {
        el_close(fd);
        return -ENOMEM;
    }
    if (el_pread(fd, phdrs, ph_bytes, (off_t)ehdr.e_phoff) != (long)ph_bytes) {
        xunmap(phdrs, ph_bytes);
        el_close(fd);
        return -ENOEXEC;
    }

    uintptr_t min_vaddr = 0;
    uintptr_t max_vaddr = 0;
    rc = validate_elf_image(fd, &ehdr, phdrs, file_size, &min_vaddr, &max_vaddr,
                            interp_path, interp_cap);
    if (rc != 0) {
        xunmap(phdrs, ph_bytes);
        el_close(fd);
        return rc;
    }

    size_t total_span = PAGE_UP(max_vaddr) - PAGE_DOWN(min_vaddr);
    void *hint = (ehdr.e_type == ET_DYN) ? NULL : (void *)PAGE_DOWN(min_vaddr);
    int map_flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (ehdr.e_type == ET_EXEC) map_flags |= MAP_FIXED_NOREPLACE;

    long base_raw = el_mmap_raw(hint, total_span, PROT_READ | PROT_WRITE, map_flags, -1, 0);
    if (ss_sys_err(base_raw) && base_raw == -EEXIST && ehdr.e_type == ET_EXEC &&
        can_overwrite_exec_range(PAGE_DOWN(min_vaddr), PAGE_UP(max_vaddr))) {
        map_flags = (map_flags & ~MAP_FIXED_NOREPLACE) | MAP_FIXED;
        base_raw = el_mmap_raw(hint, total_span, PROT_READ | PROT_WRITE, map_flags, -1, 0);
    }
    if (ss_sys_err(base_raw)) {
        el_log_str_rc("[elfloader] image mmap failed: ", path, base_raw);
        xunmap(phdrs, ph_bytes);
        el_close(fd);
        return (int)base_raw;
    }
    void *base = (void *)base_raw;

    uintptr_t load_bias = (ehdr.e_type == ET_DYN)
                              ? ((uintptr_t)base - PAGE_DOWN(min_vaddr))
                              : 0;

    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
        uintptr_t seg_start = load_bias + phdrs[i].p_vaddr;
        if (phdrs[i].p_filesz > 0) {
            /* Demand-page pure read-only segments (e.g. .rodata) via MAP_PRIVATE
               file mmap when page-aligned and isolated from adjacent segments. */
            uintptr_t seg_pg_lo = PAGE_DOWN(seg_start);
            uintptr_t seg_pg_hi = PAGE_UP(seg_start + phdrs[i].p_filesz);
            int can_mmap = ((phdrs[i].p_flags & (PF_W | PF_X)) == 0 &&
                            phdrs[i].p_memsz == phdrs[i].p_filesz &&
                            ((phdrs[i].p_vaddr ^ phdrs[i].p_offset) & (PAGE_SZ - 1)) == 0);
            if (can_mmap) {
                for (uint16_t j = 0; j < ehdr.e_phnum; j++) {
                    if (j == i || phdrs[j].p_type != PT_LOAD || phdrs[j].p_memsz == 0) continue;
                    uintptr_t o_lo = PAGE_DOWN(load_bias + phdrs[j].p_vaddr);
                    uintptr_t o_hi = PAGE_UP(load_bias + phdrs[j].p_vaddr + phdrs[j].p_memsz);
                    if (o_lo < seg_pg_hi && o_hi > seg_pg_lo) {
                        can_mmap = 0;
                        break;
                    }
                }
            }
            if (can_mmap) {
                long fm = el_mmap_raw((void *)seg_pg_lo, seg_pg_hi - seg_pg_lo,
                                      PROT_READ, MAP_PRIVATE | MAP_FIXED,
                                      fd, (off_t)PAGE_DOWN(phdrs[i].p_offset));
                if (!ss_sys_err(fm)) {
                    continue;
                }
            }
            long got = el_pread(fd, (void *)seg_start, phdrs[i].p_filesz, (off_t)phdrs[i].p_offset);
            if (got != (long)phdrs[i].p_filesz) {
                xunmap(base, total_span);
                xunmap(phdrs, ph_bytes);
                el_close(fd);
                return -EIO;
            }
        }
    }

    unsigned gated_sites = 0;
    unsigned is_go_static = 0;
    int is_pure_static = (interp_path && interp_cap > 0 && interp_path[0] == '\0');
    if ((force_rewrite || is_pure_static) && starshell_static_gate_init() == 0) {
        int gsites = starshell_static_rewrite(fd, &ehdr, phdrs, load_bias,
                                              min_vaddr, max_vaddr, base,
                                              total_span);
        if (gsites < 0) {
            el_log_str_rc("[elfloader] static gate rewrite failed: ", path, gsites);
            xunmap(base, total_span);
            xunmap(phdrs, ph_bytes);
            el_close(fd);
            return gsites;
        }
        gated_sites = (unsigned)gsites;
        if (is_pure_static && gated_sites > 0) {
            is_go_static = detect_go_static(fd, &ehdr, (uint64_t)st.st_size);
        }
    }

    for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_memsz == 0) continue;
        uintptr_t seg_start = load_bias + phdrs[i].p_vaddr;
        int prot = elf_prot_to_mmap(phdrs[i].p_flags);
        uintptr_t page_start = PAGE_DOWN(seg_start);
        uintptr_t page_end = PAGE_UP(seg_start + phdrs[i].p_memsz);
        if (prot & PROT_EXEC) {
            starshell_flush_icache(page_start, page_end - page_start);
            (void)ss_syscall5(SYS_prctl, PR_SET_JIT, 0, 0, 0, 0);
            int mrc = el_mprotect((void *)page_start, page_end - page_start, prot);
            if (mrc != 0 && (prot & PROT_WRITE)) {
                mrc = el_mprotect((void *)page_start, page_end - page_start, prot & ~PROT_WRITE);
            }
            if (mrc != 0) {
                el_log_str_rc("[elfloader] exec mprotect failed: ", path, mrc);
                if (gated_sites > 0) {
                    starshell_rewrite_on_munmap((uintptr_t)base, (uintptr_t)base + total_span);
                }
                xunmap(base, total_span);
                xunmap(phdrs, ph_bytes);
                el_close(fd);
                return mrc;
            }
        } else {
            int mrc = el_mprotect((void *)page_start, page_end - page_start, prot);
            if (mrc != 0) {
                el_log_str_rc("[elfloader] data mprotect failed: ", path, mrc);
                if (gated_sites > 0) {
                    starshell_rewrite_on_munmap((uintptr_t)base, (uintptr_t)base + total_span);
                }
                xunmap(base, total_span);
                xunmap(phdrs, ph_bytes);
                el_close(fd);
                return mrc;
            }
        }
    }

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
    out->svc_sites = gated_sites;
    out->is_go_static = is_go_static;
    if (mapped_base) *mapped_base = base;
    if (mapped_span) *mapped_span = total_span;

    xunmap(phdrs, ph_bytes);
    el_close(fd);
    return 0;
}

struct starshell_kernel_sigaction {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;
};

static int starshell_raw_rt_sigaction(int sig,
                                      const struct starshell_kernel_sigaction *act,
                                      struct starshell_kernel_sigaction *oact) {
    return (int)ss_syscall4(SYS_rt_sigaction, sig, (long)act, (long)oact,
                            (long)sizeof(unsigned long));
}

static void crash_dbg_handler(int sig, siginfo_t *info, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t pc = 0;
#if defined(__aarch64__)
    if (uc) pc = (uintptr_t)uc->uc_mcontext.pc;
#endif
    char b[256];
    size_t p = 0;
    ss_buf_append(b, sizeof(b), &p, "[STARSHELL_CRASH_DBG] pid=");
    ss_buf_append_dec(b, sizeof(b), &p, ss_syscall0(SYS_getpid));
    ss_buf_append(b, sizeof(b), &p, " sig=");
    ss_buf_append_dec(b, sizeof(b), &p, sig);
    ss_buf_append(b, sizeof(b), &p, " addr=0x");
    ss_buf_append_hex(b, sizeof(b), &p, (unsigned long)(info ? (uintptr_t)info->si_addr : 0));
    ss_buf_append(b, sizeof(b), &p, " pc=0x");
    ss_buf_append_hex(b, sizeof(b), &p, (unsigned long)pc);
    ss_buf_append(b, sizeof(b), &p, "\n");
    ss_write_fd(2, b, p);

    struct starshell_kernel_sigaction dfl;
    ss_memset(&dfl, 0, sizeof(dfl));
    dfl.handler = SIG_DFL;
    starshell_raw_rt_sigaction(sig, &dfl, NULL);
}

static void free_str_mmap(char *s) {
    if (s && s != MAP_FAILED) xunmap(s, ss_strlen(s) + 1);
}

static char *dup_str_mmap(const char *s) {
    size_t len = ss_strlen(s) + 1;
    char *copy = xmap(len);
    if (copy != MAP_FAILED) ss_memcpy(copy, s, len);
    return copy;
}

struct strv_arena {
    size_t total_bytes;
    size_t _pad;
};

static void free_strv(char **v) {
    if (!v) return;
    struct strv_arena *hdr = (struct strv_arena *)((char *)v - sizeof(*hdr));
    xunmap(hdr, hdr->total_bytes);
}

static char **dup_strv(char *const src[], int *count) {
    int n = 0;
    size_t str_bytes = 0;
    while (src && src[n]) {
        str_bytes += ss_strlen(src[n]) + 1;
        n++;
    }
    size_t ptr_bytes = ((size_t)n + 1) * sizeof(char *);
    size_t total_bytes = sizeof(struct strv_arena) + ptr_bytes + str_bytes;
    struct strv_arena *hdr = (struct strv_arena *)xmap(total_bytes);
    if (hdr == MAP_FAILED) {
        *count = -1;
        return NULL;
    }
    hdr->total_bytes = total_bytes;
    hdr->_pad = 0;
    char **copy = (char **)(hdr + 1);
    char *dst = (char *)copy + ptr_bytes;
    for (int i = 0; i < n; i++) {
        size_t len = ss_strlen(src[i]) + 1;
        ss_memcpy(dst, src[i], len);
        copy[i] = dst;
        dst += len;
    }
    copy[n] = NULL;
    *count = n;
    return copy;
}

/* Release every mapping created before the guest stack layout was rejected. */
static int stack_layout_fail(char *path_copy, char **argv_copy, char **envp_copy,
                             void *main_base, size_t main_span, void *ld_base,
                             size_t ld_span, void *stack_mem, size_t stack_sz) {
    xunmap(stack_mem, stack_sz);
    if (ld_base && ld_span) xunmap(ld_base, ld_span);
    if (main_base && main_span) xunmap(main_base, main_span);
    free_str_mmap(path_copy);
    free_strv(argv_copy);
    free_strv(envp_copy);
    return -E2BIG;
}

/* Emulate the kernel's execve() signal reset.  Kept exported because the QEMU
   child bridge reuses it before handing an image to the emulator. */
void starshell_reset_signal_state_for_exec(void) {
    for (int sig = 1; sig <= 64; sig++) {
        if (sig == SIGKILL || sig == SIGSTOP) continue;
        struct starshell_kernel_sigaction cur;
        ss_memset(&cur, 0, sizeof(cur));
        if (starshell_raw_rt_sigaction(sig, NULL, &cur) != 0) continue;
        if (cur.handler != SIG_DFL && cur.handler != SIG_IGN) {
            struct starshell_kernel_sigaction dfl;
            ss_memset(&dfl, 0, sizeof(dfl));
            dfl.handler = SIG_DFL;
            starshell_raw_rt_sigaction(sig, &dfl, NULL);
        }
    }
    {
        unsigned long empty_mask = 0;
        (void)ss_syscall4(SYS_rt_sigprocmask, SIG_SETMASK, (long)&empty_mask, 0,
                          (long)sizeof(unsigned long));
    }
    {
        stack_t dis_ss;
        ss_memset(&dis_ss, 0, sizeof(dis_ss));
        dis_ss.ss_flags = SS_DISABLE;
        (void)ss_syscall2(SYS_sigaltstack, (long)&dis_ss, 0);
    }
}

/* Classify an ELF from its header/program headers without mapping it: 1 for a
   pure static image (no PT_INTERP), 0 for a dynamic one, or a negative errno.
   Only the svc-gate-unavailable fallback needs this pre-probe. */
static int elf_probe_pure_static(const char *path) {
    long fd = ss_syscall4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return (int)fd;
    Elf64_Ehdr ehdr;
    if (el_pread((int)fd, &ehdr, sizeof(ehdr), 0) != (long)sizeof(ehdr) ||
        ss_memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 || ehdr.e_phnum == 0 ||
        ehdr.e_phentsize != sizeof(Elf64_Phdr) ||
        (uint64_t)ehdr.e_phnum * sizeof(Elf64_Phdr) > 65536) {
        el_close((int)fd);
        return -ENOEXEC;
    }
    size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = (Elf64_Phdr *)xmap(ph_bytes);
    if (phdrs == MAP_FAILED) {
        el_close((int)fd);
        return -ENOMEM;
    }
    int pure = 1;
    if (el_pread((int)fd, phdrs, ph_bytes, (off_t)ehdr.e_phoff) != (long)ph_bytes) {
        pure = -ENOEXEC;
    } else {
        for (uint16_t i = 0; i < ehdr.e_phnum; i++) {
            if (phdrs[i].p_type == PT_INTERP) {
                pure = 0;
                break;
            }
        }
    }
    xunmap(phdrs, ph_bytes);
    el_close((int)fd);
    return pure;
}

/* Hand a pure static image to the optional user-mode emulator.  A clean guest
   exit never returns (the emulator exits the process); a negative errno means
   the emulator could not be started.  Only used when the svc gate cannot be
   installed (e.g. no ARMv8.1 LSE atomics), so the fast gate path stays primary. */
static int dispatch_static_emulator(const char *elf_path, int argc,
                                    char *const argv[], char *const envp[]) {
    const char *qemu_dbg = env_lookup(envp, "STARSHELL_QEMU_DBG=");
    int qemu_rc;
    if (qemu_dbg && *qemu_dbg && qemu_dbg[0] != '0')
        el_log_str_rc("[elfloader] qemu static: ", elf_path, 0);
#ifdef STARSHELL_GLIBC_EXEC
    qemu_rc = starshell_qemu_guest_dispatch(elf_path, argc, argv, envp);
#else
    qemu_rc = starshell_qemu_host_dispatch(elf_path, argc, argv, envp);
#endif
    if (qemu_rc >= 0) (void)ss_syscall1(SYS_exit_group, (long)qemu_rc);
    el_log_str_rc("[elfloader] static ELF emulator failed: ", elf_path, qemu_rc);
    return qemu_rc;
}

int starshell_elf_load_and_exec(const char *elf_path,
                                int argc,
                                char *const argv[],
                                char *const envp[]) {
    const char *pre_full = env_lookup(envp, "STARSHELL_FULL_SVC_REWRITE=");
    if ((!pre_full || pre_full[0] != '1') && starshell_env_merge) {
        char **merged = starshell_env_merge(envp);
        if (merged) envp = (char *const *)merged;
    }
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

    const char *full_env = env_lookup(envp, "STARSHELL_FULL_SVC_REWRITE=");
    const int full_svc_rewrite = (full_env && full_env[0] == '1') ? 1 : 0;
    starshell_static_rewrite_set_sysroot(env_lookup(envp, "STARSHELL_SYSROOT="));

    /* Pure static images normally run through the svc gate (rewritten in
       load_elf_image).  Only when the gate cannot be installed fall back to the
       optional user-mode emulator, which maps the image itself; mapping it
       first would put a static ET_EXEC at its fixed address for nothing. */
    {
        int pure_static = elf_probe_pure_static(elf_path);
        if (pure_static > 0 && starshell_static_gate_init() != 0) {
            int qrc = dispatch_static_emulator(elf_path, argc, argv, envp);
            free_str_mmap(path_copy);
            free_strv(argv_copy);
            free_strv(envp_copy);
            return qrc;
        }
    }

    starshell_elf_info_t main_info;
    ss_memset(&main_info, 0, sizeof(main_info));
    char interp[PATH_MAX];
    interp[0] = '\0';
    void *main_base = NULL;
    size_t main_span = 0;
    int rc = load_elf_image(elf_path, &main_info, interp, sizeof(interp),
                            &main_base, &main_span, full_svc_rewrite);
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
    const int is_static_elf = (interp[0] == '\0');
    if (!is_static_elf) {
        char resolved_interp[PATH_MAX];
        resolved_interp[0] = '\0';
        const char *interp_to_load = interp;
        const char *base = ss_strrchr(interp, '/');
        base = base ? base + 1 : interp;
        const char *glibc_dir = env_lookup(envp, "STARSHELL_GLIBC_DIR=");
        if (!full_svc_rewrite && ss_strcmp(base, "ld-linux-aarch64.so.1") == 0 &&
            glibc_dir && *glibc_dir) {
            size_t rp = 0;
            ss_buf_append(resolved_interp, sizeof(resolved_interp), &rp, glibc_dir);
            ss_buf_append(resolved_interp, sizeof(resolved_interp), &rp, "/ld-linux-aarch64.so.1");
            if (ss_syscall4(SYS_faccessat, AT_FDCWD, (long)resolved_interp, R_OK, 0) == 0) {
                interp_to_load = resolved_interp;
            }
        }
        if (interp_to_load == interp && interp[0] == '/' &&
            ss_syscall4(SYS_faccessat, AT_FDCWD, (long)interp, R_OK, 0) != 0) {
            const char *sysroot = env_lookup(envp, "STARSHELL_SYSROOT=");
            if (!sysroot || !*sysroot) {
                el_log_str_rc("[elfloader] interp missing and STARSHELL_SYSROOT unset: ", interp, -ENOENT);
                if (main_base && main_span) xunmap(main_base, main_span);
                free_str_mmap(path_copy);
                free_strv(argv_copy);
                free_strv(envp_copy);
                return -ENOENT;
            }
            if (el_resolve_guest_path(sysroot, interp, resolved_interp, sizeof(resolved_interp)) != 0 ||
                ss_syscall4(SYS_faccessat, AT_FDCWD, (long)resolved_interp, R_OK, 0) != 0) {
                size_t rp = 0;
                ss_buf_append(resolved_interp, sizeof(resolved_interp), &rp, sysroot);
                ss_buf_append(resolved_interp, sizeof(resolved_interp), &rp, interp);
            }
            interp_to_load = resolved_interp;
        }
        starshell_elf_info_t interp_info;
        ss_memset(&interp_info, 0, sizeof(interp_info));
        rc = load_elf_image(interp_to_load, &interp_info, NULL, 0,
                            &ld_base, &ld_span, full_svc_rewrite);
        if (rc != 0) {
            el_log_str_rc("[elfloader] interp load failed: ", interp_to_load, rc);
            if (main_base && main_span) xunmap(main_base, main_span);
            free_str_mmap(path_copy);
            free_strv(argv_copy);
            free_strv(envp_copy);
            return rc;
        }
        jump_entry = interp_info.entry;
        interp_base = interp_info.load_bias;
    }

    size_t stack_sz = 8 * 1024 * 1024;
    long stack_raw = el_mmap_raw(NULL, stack_sz, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (ss_sys_err(stack_raw)) {
        if (ld_base && ld_span) xunmap(ld_base, ld_span);
        if (main_base && main_span) xunmap(main_base, main_span);
        free_str_mmap(path_copy);
        free_strv(argv_copy);
        free_strv(envp_copy);
        return (int)stack_raw;
    }
    void *stack_mem = (void *)stack_raw;

    uintptr_t sp = ((uintptr_t)stack_mem + stack_sz) & ~15UL;
    uint8_t random_bytes[16];
    ss_memset(random_bytes, 0, sizeof(random_bytes));
    long rnd_got = ss_syscall3(SYS_getrandom, (long)random_bytes, (long)sizeof(random_bytes), 0);
    if (rnd_got != (long)sizeof(random_bytes)) {
        uint64_t seed = ((uint64_t)ss_syscall0(SYS_getpid) << 32) ^
                        (uint64_t)(uintptr_t)stack_mem ^ 0x9e3779b97f4a7c15ULL;
        for (size_t i = 0; i < sizeof(random_bytes); i++) {
            seed ^= seed >> 12;
            seed ^= seed << 25;
            seed ^= seed >> 27;
            random_bytes[i] = (uint8_t)((seed * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
    sp -= sizeof(random_bytes);
    uintptr_t random_ptr = sp;
    ss_memcpy((void *)random_ptr, random_bytes, sizeof(random_bytes));

    int envc = 0;
    if (envp) {
        while (envp[envc]) envc++;
    }

    char self_exe_env[PATH_MAX + 32];
    const char *guest_execfn = elf_path;
    {
        const char *sysroot = env_lookup(envp, "STARSHELL_SYSROOT=");
        if (sysroot && *sysroot) {
            size_t slen = ss_strlen(sysroot);
            if (ss_strncmp(elf_path, sysroot, slen) == 0 && elf_path[slen] == '/') {
                guest_execfn = elf_path + slen;
            }
        }
        const char *execfn_env = env_lookup(envp, "STARSHELL_EXECFN=");
        if (execfn_env && *execfn_env) guest_execfn = execfn_env;
        size_t sep = 0;
        ss_buf_append(self_exe_env, sizeof(self_exe_env), &sep, "STARSHELL_SELF_EXE=");
        ss_buf_append(self_exe_env, sizeof(self_exe_env), &sep, guest_execfn);
    }

    int has_self_exe = 0;
    int godebug_idx = -1;
    int tunables_idx = -1;
    int ldpath_idx = -1;
    const char *glibc_dir_env = env_lookup(envp, "STARSHELL_GLIBC_DIR=");
    for (int i = 0; i < envc; i++) {
        if (ss_strncmp(envp[i], "STARSHELL_SELF_EXE=", 19) == 0) {
            has_self_exe = 1;
        } else if (ss_strncmp(envp[i], "GODEBUG=", 8) == 0) {
            godebug_idx = i;
        } else if (ss_strncmp(envp[i], "GLIBC_TUNABLES=", 15) == 0) {
            tunables_idx = i;
        } else if (ss_strncmp(envp[i], "LD_LIBRARY_PATH=", 16) == 0) {
            ldpath_idx = i;
        }
    }

    char ldpath_env[PATH_MAX * 4];
    int replace_ldpath = 0;
    if (full_svc_rewrite && ldpath_idx >= 0 && glibc_dir_env && *glibc_dir_env) {
        const char *cur = envp[ldpath_idx] + 16;
        size_t glen = ss_strlen(glibc_dir_env);
        if (ss_strncmp(cur, glibc_dir_env, glen) == 0 &&
            (cur[glen] == ':' || cur[glen] == '\0')) {
            const char *rest = cur + glen;
            if (*rest == ':') rest++;
            size_t lp = 0;
            ss_buf_append(ldpath_env, sizeof(ldpath_env), &lp, "LD_LIBRARY_PATH=");
            ss_buf_append(ldpath_env, sizeof(ldpath_env), &lp, rest);
            replace_ldpath = 1;
        }
    }

    char godebug_env[512];
    int inject_godebug_new = 0;
    int replace_godebug = 0;
    if (main_info.is_go_static && main_info.svc_sites > 0) {
        size_t gp = 0;
        if (godebug_idx < 0) {
            ss_buf_append(godebug_env, sizeof(godebug_env), &gp, "GODEBUG=asyncpreemptoff=1");
            inject_godebug_new = 1;
        } else {
            const char *cur = envp[godebug_idx] + 8;
            if (ss_strstr(cur, "asyncpreemptoff=") == NULL) {
                ss_buf_append(godebug_env, sizeof(godebug_env), &gp, "GODEBUG=");
                if (*cur) {
                    ss_buf_append(godebug_env, sizeof(godebug_env), &gp, cur);
                    ss_buf_append(godebug_env, sizeof(godebug_env), &gp, ",");
                }
                ss_buf_append(godebug_env, sizeof(godebug_env), &gp, "asyncpreemptoff=1");
                replace_godebug = 1;
            }
        }
    }

    char tunables_env[512];
    int inject_tunables_new = 0;
    int replace_tunables = 0;
    if (full_svc_rewrite) {
        size_t tp = 0;
        if (tunables_idx < 0) {
            ss_buf_append(tunables_env, sizeof(tunables_env), &tp,
                          "GLIBC_TUNABLES=glibc.rtld.seal=0:glibc.pthread.rseq=0");
            inject_tunables_new = 1;
        } else {
            const char *cur = envp[tunables_idx] + 15;
            if (ss_strstr(cur, "glibc.rtld.seal=") == NULL) {
                ss_buf_append(tunables_env, sizeof(tunables_env), &tp, "GLIBC_TUNABLES=");
                if (*cur) {
                    ss_buf_append(tunables_env, sizeof(tunables_env), &tp, cur);
                    ss_buf_append(tunables_env, sizeof(tunables_env), &tp, ":");
                }
                ss_buf_append(tunables_env, sizeof(tunables_env), &tp, "glibc.rtld.seal=0");
                replace_tunables = 1;
            }
        }
    }

    /* Count output env entries (dropping patched-glibc LD_PRELOAD in full_svc_rewrite). */
    int kept_envc = 0;
    size_t str_area = ss_strlen(guest_execfn) + 1;
    int str_overflow = 0;
    for (int i = 0; i < argc; i++) {
        size_t len = ss_strlen(argv[i]) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
    }
    for (int i = 0; i < envc; i++) {
        if (full_svc_rewrite && ss_strncmp(envp[i], "LD_PRELOAD=", 11) == 0 &&
            ss_strstr(envp[i], "libfs_shim_glibc.so") != NULL) {
            continue;
        }
        const char *e = (ss_strncmp(envp[i], "STARSHELL_SELF_EXE=", 19) == 0) ? self_exe_env
                      : (replace_godebug && i == godebug_idx) ? godebug_env
                      : (replace_tunables && i == tunables_idx) ? tunables_env
                      : (replace_ldpath && i == ldpath_idx) ? ldpath_env
                      : envp[i];
        size_t len = ss_strlen(e) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
        kept_envc++;
    }
    int out_envc = kept_envc + (has_self_exe ? 0 : 1) +
                   (inject_godebug_new ? 1 : 0) + (inject_tunables_new ? 1 : 0);
    if (!has_self_exe) {
        size_t len = ss_strlen(self_exe_env) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
    }
    if (inject_godebug_new) {
        size_t len = ss_strlen(godebug_env) + 1;
        if (__builtin_add_overflow(str_area, len, &str_area)) str_overflow = 1;
    }
    if (inject_tunables_new) {
        size_t len = ss_strlen(tunables_env) + 1;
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
                                     stack_mem, stack_sz);
        }
    }

    sp -= str_area;
    char *str_cursor = (char *)sp;
    uintptr_t *guest_argv = (uintptr_t *)xmap(sizeof(uintptr_t) * ptr_slots);
    if (guest_argv == MAP_FAILED) {
        return stack_layout_fail(path_copy, argv_copy, envp_copy,
                                 main_base, main_span, ld_base, ld_span,
                                 stack_mem, stack_sz);
    }
    for (int i = 0; i < argc; i++) {
        size_t len = ss_strlen(argv[i]) + 1;
        ss_memcpy(str_cursor, argv[i], len);
        guest_argv[i] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    uintptr_t *guest_envp = guest_argv + argc;
    int env_out_i = 0;
    for (int i = 0; i < envc; i++) {
        if (full_svc_rewrite && ss_strncmp(envp[i], "LD_PRELOAD=", 11) == 0 &&
            ss_strstr(envp[i], "libfs_shim_glibc.so") != NULL) {
            continue;
        }
        const char *e = (ss_strncmp(envp[i], "STARSHELL_SELF_EXE=", 19) == 0) ? self_exe_env
                      : (replace_godebug && i == godebug_idx) ? godebug_env
                      : (replace_tunables && i == tunables_idx) ? tunables_env
                      : (replace_ldpath && i == ldpath_idx) ? ldpath_env
                      : envp[i];
        size_t len = ss_strlen(e) + 1;
        ss_memcpy(str_cursor, e, len);
        guest_envp[env_out_i++] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    if (!has_self_exe) {
        size_t len = ss_strlen(self_exe_env) + 1;
        ss_memcpy(str_cursor, self_exe_env, len);
        guest_envp[env_out_i++] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    if (inject_godebug_new) {
        size_t len = ss_strlen(godebug_env) + 1;
        ss_memcpy(str_cursor, godebug_env, len);
        guest_envp[env_out_i++] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    if (inject_tunables_new) {
        size_t len = ss_strlen(tunables_env) + 1;
        ss_memcpy(str_cursor, tunables_env, len);
        guest_envp[env_out_i++] = (uintptr_t)str_cursor;
        str_cursor += len;
    }
    size_t execfn_len = ss_strlen(guest_execfn) + 1;
    ss_memcpy(str_cursor, guest_execfn, execfn_len);
    uintptr_t guest_execfn_ptr = (uintptr_t)str_cursor;
    str_cursor += execfn_len;
    envc = out_envc;

    unsigned long clktck = ss_getauxval(AT_CLKTCK);
    if (clktck == 0) clktck = 100;
    uintptr_t auxv[] = {
        AT_PHDR,   main_info.phdr,
        AT_PHENT,  main_info.phent,
        AT_PHNUM,  main_info.phnum,
        AT_PAGESZ, PAGE_SZ,
        AT_CLKTCK, (uintptr_t)clktck,
        AT_HWCAP,  (uintptr_t)ss_getauxval(AT_HWCAP),
        AT_HWCAP2, (uintptr_t)ss_getauxval(AT_HWCAP2),
        AT_BASE,   interp_base,
        AT_ENTRY,  main_info.entry,
        AT_RANDOM, random_ptr,
        AT_EXECFN, guest_execfn_ptr,
        AT_UID,    (uintptr_t)ss_syscall0(SYS_getuid),
        AT_EUID,   (uintptr_t)ss_syscall0(SYS_geteuid),
        AT_GID,    (uintptr_t)ss_syscall0(SYS_getgid),
        AT_EGID,   (uintptr_t)ss_syscall0(SYS_getegid),
        AT_SECURE, 0,
        AT_NULL,   0,
    };

    /* ptr_slots was computed and validated together with the stack footprint. */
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
    ss_memcpy((void *)slot, auxv, sizeof(auxv));

    if (is_static_elf || full_svc_rewrite) {
        uintptr_t *env_on_stack =
            (uintptr_t *)(sp + (1 + (size_t)argc + 1) * sizeof(uintptr_t));
        starshell_static_gate_set_env((char *const *)env_on_stack);
    }

    xunmap(guest_argv, sizeof(uintptr_t) * ptr_slots);
    const char *crash_dbg_val = env_lookup(envp, "STARSHELL_CRASH_DBG=");
    int enable_crash_dbg = (crash_dbg_val && *crash_dbg_val && *crash_dbg_val != '0');

    free_str_mmap(path_copy);
    free_strv(argv_copy);
    free_strv(envp_copy);

    /* Emulate kernel execve() FD_CLOEXEC cleanup using raw getdents64. */
    {
        long dfd_raw = ss_syscall4(SYS_openat, AT_FDCWD, (long)"/proc/self/fd",
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        if (dfd_raw >= 0) {
            int dfd = (int)dfd_raw;
            int to_close[1024];
            int nclose = 0;
            char dbuf[4096];
            long nread;
            while ((nread = ss_syscall3(SYS_getdents64, (long)dfd, (long)dbuf, (long)sizeof(dbuf))) > 0) {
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
                        int fd = ss_atoi(de->d_name);
                        if (fd >= 3 && fd != dfd && nclose < 1024) {
                            long fl = ss_syscall3(SYS_fcntl, (long)fd, F_GETFD, 0);
                            if (fl >= 0 && (fl & FD_CLOEXEC)) to_close[nclose++] = fd;
                        }
                    }
                    off += (long)de->d_reclen;
                }
            }
            el_close(dfd);
            for (int i = 0; i < nclose; i++) el_close(to_close[i]);
        } else {
            for (int fd = 3; fd < 1024; fd++) {
                long fl = ss_syscall3(SYS_fcntl, (long)fd, F_GETFD, 0);
                if (fl >= 0 && (fl & FD_CLOEXEC)) el_close(fd);
            }
        }
    }

    starshell_reset_signal_state_for_exec();
    if (enable_crash_dbg) {
        struct starshell_kernel_sigaction sa;
        ss_memset(&sa, 0, sizeof(sa));
        sa.handler = (void (*)(int))crash_dbg_handler;
        sa.flags = SA_SIGINFO | SA_ONSTACK;
        starshell_raw_rt_sigaction(SIGILL, &sa, NULL);
        starshell_raw_rt_sigaction(SIGSEGV, &sa, NULL);
        starshell_raw_rt_sigaction(SIGBUS, &sa, NULL);
    }
    (void)ss_syscall5(SYS_prctl, PR_SET_JIT, 0, 0, 0, 0);
    starshell_guest_switch(jump_entry, sp);
}
