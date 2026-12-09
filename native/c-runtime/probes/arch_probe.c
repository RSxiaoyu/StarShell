#define _GNU_SOURCE
#include "probes.h"

#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <link.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
#ifndef SYS_memfd_create
#define SYS_memfd_create 279
#endif

extern int OH_LOG_Print(int log_type, int level, unsigned int domain,
                        const char *tag, const char *fmt, ...);

static void probe_log(FILE *fp, const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(buf)) buf[sizeof(buf) - 1] = '\0';
    OH_LOG_Print(0, 4, 0, "StarShellProbe", "%{public}s", buf);
    if (fp) {
        fprintf(fp, "%s\n", buf);
        fflush(fp);
    }
}

/* Parse ELF64 from mapped/read buffer to locate ss_probe_magic file offset and RX/RW segments. */
static int find_elf_symbol_file_offset(const uint8_t *buf, size_t len, const char *sym_name,
                                       uint64_t *out_sym_file_off,
                                       uint64_t *out_rx_off, uint64_t *out_rx_sz) {
    if (len < sizeof(Elf64_Ehdr)) return -1;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return -1;

    uint64_t rx_vaddr = 0, rx_off = 0, rx_sz = 0;
    if (eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf64_Phdr) <= len) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(buf + eh->e_phoff);
        for (uint16_t i = 0; i < eh->e_phnum; i++) {
            if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X)) {
                rx_vaddr = ph[i].p_vaddr;
                rx_off = ph[i].p_offset;
                rx_sz = ph[i].p_memsz;
                break;
            }
        }
    }
    if (out_rx_off) *out_rx_off = rx_off;
    if (out_rx_sz) *out_rx_sz = rx_sz;

    if (eh->e_shoff == 0 || eh->e_shoff + (size_t)eh->e_shnum * sizeof(Elf64_Shdr) > len) return -1;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_DYNSYM) continue;
        if (sh[i].sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr *str_sh = &sh[sh[i].sh_link];
        if (sh[i].sh_offset + sh[i].sh_size > len || str_sh->sh_offset + str_sh->sh_size > len) continue;
        const Elf64_Sym *syms = (const Elf64_Sym *)(buf + sh[i].sh_offset);
        const char *strs = (const char *)(buf + str_sh->sh_offset);
        size_t nsyms = sh[i].sh_size / sizeof(Elf64_Sym);
        for (size_t j = 0; j < nsyms; j++) {
            if (syms[j].st_name >= str_sh->sh_size) continue;
            const char *name = strs + syms[j].st_name;
            if (strcmp(name, sym_name) == 0 && syms[j].st_value != 0) {
                uint64_t foff = syms[j].st_value - rx_vaddr + rx_off;
                if (out_sym_file_off) *out_sym_file_off = foff;
                return 0;
            }
        }
    }
    return -1;
}

typedef struct {
    uintptr_t rx_start;
    uintptr_t rx_end;
    uintptr_t rw_start;
    uintptr_t rw_end;
} SoSegInfo;

static int find_so_maps(const char *substr, SoSegInfo *out) {
    memset(out, 0, sizeof(*out));
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, substr)) continue;
        unsigned long s = 0, e = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &s, &e, perms) == 3) {
            if (perms[2] == 'x' && out->rx_start == 0) {
                out->rx_start = (uintptr_t)s;
                out->rx_end = (uintptr_t)e;
            } else if (perms[1] == 'w' && out->rw_start == 0) {
                out->rw_start = (uintptr_t)s;
                out->rw_end = (uintptr_t)e;
            }
        }
    }
    fclose(f);
    return (out->rx_start != 0) ? 0 : -1;
}

static void run_probe_a(const char *bundle_code_dir, FILE *fp) {
    probe_log(fp, "=== PROBE A: L1 AOT pre-signed .so gate (no prctl 0x6a6974) ===");

    char so_path[PATH_MAX];
    if (bundle_code_dir && *bundle_code_dir) {
        snprintf(so_path, sizeof(so_path), "%s/libs/arm64/libss_probe.so", bundle_code_dir);
    } else {
        snprintf(so_path, sizeof(so_path), "/data/storage/el1/bundle/libs/arm64/libss_probe.so");
    }
    if (access(so_path, F_OK) != 0) {
        snprintf(so_path, sizeof(so_path), "/data/storage/el1/bundle/libs/arm64/libss_probe.so");
    }
    probe_log(fp, "[A] target so_path=%s access=%d errno=%d", so_path, access(so_path, R_OK), errno);

    /* Test A1: open(O_RDONLY) + mmap(PROT_READ|PROT_EXEC, MAP_PRIVATE, fd, 0) */
    int a1_mmap_ok = 0;
    int a1_exec_ok = 0;
    int a1_errno = 0;
    int fd = open(so_path, O_RDONLY);
    if (fd < 0) {
        a1_errno = errno;
        probe_log(fp, "[A1] open failed errno=%d (%s)", a1_errno, strerror(a1_errno));
    } else {
        struct stat st;
        if (fstat(fd, &st) != 0) {
            probe_log(fp, "[A1] fstat failed errno=%d", errno);
        } else {
            size_t flen = (size_t)st.st_size;
            uint8_t *tmp_buf = (uint8_t *)malloc(flen);
            uint64_t sym_foff = 0, rx_off = 0, rx_sz = 0;
            int elf_ok = -1;
            if (tmp_buf) {
                ssize_t rd = pread(fd, tmp_buf, flen, 0);
                if (rd == (ssize_t)flen) {
                    elf_ok = find_elf_symbol_file_offset(tmp_buf, flen, "ss_probe_magic",
                                                         &sym_foff, &rx_off, &rx_sz);
                }
                free(tmp_buf);
            }
            probe_log(fp, "[A1] file_size=%zu elf_ok=%d sym_foff=0x%" PRIx64 " rx_off=0x%" PRIx64 " rx_sz=0x%" PRIx64,
                      flen, elf_ok, sym_foff, rx_off, rx_sz);

            errno = 0;
            void *map = mmap(NULL, flen, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
            if (map == MAP_FAILED) {
                a1_errno = errno;
                probe_log(fp, "[A1] mmap(NULL, %zu, PROT_READ|PROT_EXEC, MAP_PRIVATE, fd, 0) FAILED errno=%d (%s)",
                          flen, a1_errno, strerror(a1_errno));
            } else {
                a1_mmap_ok = 1;
                probe_log(fp, "[A1] mmap(PROT_READ|PROT_EXEC, off=0) SUCCEEDED addr=%p", map);
                if (elf_ok == 0 && sym_foff < flen) {
                    pid_t pid = fork();
                    if (pid == 0) {
                        uint32_t (*fn)(uint32_t) = (uint32_t (*)(uint32_t))((uintptr_t)map + sym_foff);
                        uint32_t res = fn(0);
                        _exit(res == 0x53544152u ? 0 : 42);
                    }
                    int cst = 0;
                    waitpid(pid, &cst, 0);
                    if (WIFEXITED(cst) && WEXITSTATUS(cst) == 0) {
                        a1_exec_ok = 1;
                        probe_log(fp, "[A1] direct call in mapped page SUCCEEDED (ret=0x53544152)");
                    } else if (WIFSIGNALED(cst)) {
                        probe_log(fp, "[A1] direct call CRASHED signal=%d (%s)",
                                  WTERMSIG(cst), strsignal(WTERMSIG(cst)));
                    } else {
                        probe_log(fp, "[A1] direct call exited status=%d", WEXITSTATUS(cst));
                    }
                }
                munmap(map, flen);
            }

            /* Also test page-aligned PT_LOAD RX slice if offset != 0 */
            if (elf_ok == 0 && rx_sz > 0) {
                off_t pg_off = (off_t)(rx_off & ~0xFFFULL);
                size_t pg_len = (size_t)(((rx_off - (uint64_t)pg_off) + rx_sz + 0xFFFULL) & ~0xFFFULL);
                errno = 0;
                void *rx_map = mmap(NULL, pg_len, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, pg_off);
                if (rx_map == MAP_FAILED) {
                    probe_log(fp, "[A1-RX] mmap(PT_LOAD RX off=0x%lx len=%zu) FAILED errno=%d (%s)",
                              (long)pg_off, pg_len, errno, strerror(errno));
                } else {
                    probe_log(fp, "[A1-RX] mmap(PT_LOAD RX off=0x%lx len=%zu) SUCCEEDED addr=%p",
                              (long)pg_off, pg_len, rx_map);
                    munmap(rx_map, pg_len);
                }
            }
        }
        close(fd);
    }

    /* Test A2: dlopen("libss_probe.so", RTLD_NOW) + mremap/mmap segment tests */
    int a2_dlopen_ok = 0;
    int a2_mremap_ok = 0;
    int a2_rw_mmap_ok = 0;
    int a2_mprotect_rwx_ok = 0;
    dlerror();
    void *h = dlopen("libss_probe.so", RTLD_NOW);
    if (!h) {
        const char *e1 = dlerror();
        probe_log(fp, "[A2] dlopen(libss_probe.so) failed: %s; trying full path", e1 ? e1 : "?");
        h = dlopen(so_path, RTLD_NOW);
    }
    if (!h) {
        const char *e2 = dlerror();
        probe_log(fp, "[A2] dlopen(full_path) FAILED: %s", e2 ? e2 : "?");
    } else {
        uint32_t (*fn)(uint32_t) = (uint32_t (*)(uint32_t))dlsym(h, "ss_probe_magic");
        if (!fn) {
            probe_log(fp, "[A2] dlsym(ss_probe_magic) FAILED: %s", dlerror());
        } else {
            uint32_t val = fn(0);
            Dl_info dli;
            memset(&dli, 0, sizeof(dli));
            dladdr((void *)fn, &dli);
            a2_dlopen_ok = (val == 0x53544152u);
            probe_log(fp, "[A2] dlopen+dlsym OK: base=%p sym=%p fn(0)=0x%08x",
                      dli.dli_fbase, (void *)fn, val);

            SoSegInfo seg;
            if (find_so_maps("libss_probe.so", &seg) == 0) {
                size_t rx_len = (size_t)(seg.rx_end - seg.rx_start);
                size_t sym_off_in_rx = (uintptr_t)fn - seg.rx_start;
                probe_log(fp, "[A2] maps: RX=0x%lx-0x%lx (%zu) RW=0x%lx-0x%lx",
                          (unsigned long)seg.rx_start, (unsigned long)seg.rx_end, rx_len,
                          (unsigned long)seg.rw_start, (unsigned long)seg.rw_end);

                /* Fork child to test mremap(MREMAP_FIXED), RW mmap(MAP_FIXED), mprotect(RWX) */
                int pfd[2];
                if (pipe(pfd) == 0) {
                    pid_t pid = fork();
                    if (pid == 0) {
                        close(pfd[0]);
                        int res[6] = {0, 0, 0, 0, 0, 0}; /* [mremap_ok, mremap_errno, rw_ok, rw_errno, rwx_ok, rwx_errno] */

                        void *target_va = mmap(NULL, rx_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        if (target_va != MAP_FAILED) {
                            errno = 0;
                            void *remapped = mremap((void *)seg.rx_start, rx_len, rx_len,
                                                    MREMAP_MAYMOVE | MREMAP_FIXED, target_va);
                            if (remapped == MAP_FAILED) {
                                res[0] = 0;
                                res[1] = errno;
                            } else {
                                res[0] = 1;
                                /* Test if calling relocated RX works */
                                uint32_t (*rfn)(uint32_t) = (uint32_t (*)(uint32_t))((uintptr_t)remapped + sym_off_in_rx);
                                if (rfn(0) == 0x53544152u) res[0] = 2;
                            }
                        } else {
                            res[1] = errno;
                        }

                        if (seg.rw_start != 0) {
                            errno = 0;
                            void *ov = mmap((void *)seg.rw_start, 4096, PROT_READ | PROT_WRITE,
                                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
                            if (ov == MAP_FAILED) {
                                res[2] = 0;
                                res[3] = errno;
                            } else {
                                *(volatile uint32_t *)ov = 0x12345678u;
                                res[2] = (*(volatile uint32_t *)ov == 0x12345678u) ? 1 : 0;
                            }
                        }

                        /* Test mprotect(RX -> RWX) */
                        uintptr_t rx_probe_addr = (res[0] == 0) ? seg.rx_start : 0;
                        if (rx_probe_addr != 0) {
                            errno = 0;
                            if (mprotect((void *)rx_probe_addr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
                                res[4] = 1;
                            } else {
                                res[4] = 0;
                                res[5] = errno;
                            }
                        }
                        (void)write(pfd[1], res, sizeof(res));
                        close(pfd[1]);
                        _exit(0);
                    }
                    close(pfd[1]);
                    int res[6] = {0};
                    ssize_t r = read(pfd[0], res, sizeof(res));
                    close(pfd[0]);
                    int cst = 0;
                    waitpid(pid, &cst, 0);
                    if (r == (ssize_t)sizeof(res)) {
                        a2_mremap_ok = res[0];
                        a2_rw_mmap_ok = res[2];
                        a2_mprotect_rwx_ok = res[4];
                        probe_log(fp, "[A2-child] mremap(MREMAP_FIXED)=%d (errno=%d %s), rw_mmap(MAP_FIXED)=%d (errno=%d %s), mprotect(RWX)=%d (errno=%d %s)",
                                  res[0], res[1], res[1] ? strerror(res[1]) : "ok",
                                  res[2], res[3], res[3] ? strerror(res[3]) : "ok",
                                  res[4], res[5], res[5] ? strerror(res[5]) : "ok");
                    } else {
                        probe_log(fp, "[A2-child] terminated abnormally status=0x%x (WTERMSIG=%d)",
                                  cst, WIFSIGNALED(cst) ? WTERMSIG(cst) : -1);
                    }
                }
            } else {
                probe_log(fp, "[A2] could not find libss_probe.so in /proc/self/maps");
            }
        }
    }

    probe_log(fp, "[A-VERDICT] A1_mmap_exec=%s A1_direct_call=%s | A2_dlopen_direct=%s A2_mremap_fixed=%d A2_rw_mmap_fixed=%d A2_mprotect_rwx=%d",
              a1_mmap_ok ? "ALLOW" : "BLOCKED",
              a1_exec_ok ? "OK" : "FAIL",
              a2_dlopen_ok ? "OK" : "FAIL",
              a2_mremap_ok, a2_rw_mmap_ok, a2_mprotect_rwx_ok);
    if (!a1_mmap_ok || !a1_exec_ok) {
        probe_log(fp, "[A-CONCLUSION] L1 pre-signed .so MUST use: dlopen() in-place load + guest_base == 0 direct jump (raw mmap(PROT_EXEC) blocked errno=%d)",
                  a1_errno);
    } else {
        probe_log(fp, "[A-CONCLUSION] L1 pre-signed .so: both raw mmap(PROT_EXEC) and dlopen() work; prefer dlopen() + guest_base == 0 if reloc/TLS needed");
    }
}

static long read_vm_rss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long rss = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            sscanf(line + 6, "%ld", &rss);
            break;
        }
    }
    fclose(f);
    return rss;
}

static int count_proc_maps(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    int cnt = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) cnt++;
    fclose(f);
    return cnt;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static void run_probe_b(const char *files_dir, FILE *fp) {
    probe_log(fp, "=== PROBE B: UML 6.18 + fork() MMU shared page pool (16 MiB, 2000x 4KiB MAP_FIXED) ===");

    /* B0: Test memfd_create in isolated fork so seccomp SIGSYS won't kill us */
    {
        int pfd[2];
        if (pipe(pfd) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(pfd[0]);
                errno = 0;
                int mfd = (int)syscall(SYS_memfd_create, "ss_probe_memfd", MFD_CLOEXEC);
                int out[2] = {mfd, (mfd < 0) ? errno : 0};
                if (mfd >= 0) close(mfd);
                (void)write(pfd[1], out, sizeof(out));
                close(pfd[1]);
                _exit(0);
            }
            close(pfd[1]);
            int out[2] = {-1, 0};
            ssize_t r = read(pfd[0], out, sizeof(out));
            close(pfd[0]);
            int cst = 0;
            waitpid(pid, &cst, 0);
            if (WIFSIGNALED(cst)) {
                probe_log(fp, "[B0] memfd_create KILLED by signal=%d (%s)", WTERMSIG(cst), strsignal(WTERMSIG(cst)));
            } else if (r == (ssize_t)sizeof(out)) {
                probe_log(fp, "[B0] memfd_create rc=%d errno=%d (%s)",
                          out[0], out[1], out[1] ? strerror(out[1]) : "ok");
            }
        }
    }

    /* Check max_map_count */
    {
        FILE *mf = fopen("/proc/sys/vm/max_map_count", "r");
        if (mf) {
            long mmc = -1;
            if (fscanf(mf, "%ld", &mmc) == 1) {
                probe_log(fp, "[B] /proc/sys/vm/max_map_count = %ld", mmc);
            }
            fclose(mf);
        } else {
            probe_log(fp, "[B] /proc/sys/vm/max_map_count unreadable errno=%d", errno);
        }
    }

    char shm_path[PATH_MAX];
    snprintf(shm_path, sizeof(shm_path), "%s/ss_probe_shm.bin", files_dir);
    int shm_fd = open(shm_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (shm_fd < 0) {
        probe_log(fp, "[B] open(%s) failed errno=%d (%s)", shm_path, errno, strerror(errno));
        return;
    }
    const size_t pool_bytes = 16u * 1024u * 1024u;
    if (ftruncate(shm_fd, (off_t)pool_bytes) != 0) {
        probe_log(fp, "[B] ftruncate(16MiB) failed errno=%d (%s)", errno, strerror(errno));
        close(shm_fd);
        unlink(shm_path);
        return;
    }
    uint8_t *parent_pool = (uint8_t *)mmap(NULL, pool_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (parent_pool == MAP_FAILED) {
        probe_log(fp, "[B] parent mmap(MAP_SHARED, 16MiB) failed errno=%d (%s)", errno, strerror(errno));
        close(shm_fd);
        unlink(shm_path);
        return;
    }

    const int n_pages = 2000;
    /* Use strided physical pages (i * 2) so Linux cannot merge adjacent MAP_FIXED VMAs */
    for (int i = 0; i < n_pages; i++) {
        size_t phys_off = (size_t)(i * 2) * 4096u;
        volatile uint32_t *p = (volatile uint32_t *)(parent_pool + phys_off);
        p[0] = 0xA5A50000u ^ (uint32_t)i;
        p[1023] = 0x5A5A0000u + (uint32_t)i;
    }

    typedef struct {
        int mapped_ok;
        int mmap_errno;
        int read_mismatch;
        long rss_before_kb;
        long rss_after_kb;
        int maps_before;
        int maps_after;
        uint64_t total_ns;
        uint64_t min_ns;
        uint64_t p50_ns;
        uint64_t p90_ns;
        uint64_t p99_ns;
        uint64_t max_ns;
    } ProbeBReport;

    int pfd[2];
    if (pipe(pfd) != 0) {
        munmap(parent_pool, pool_bytes);
        close(shm_fd);
        unlink(shm_path);
        return;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        ProbeBReport rep;
        memset(&rep, 0, sizeof(rep));

        size_t guest_bytes = (size_t)n_pages * 4096u;
        void *guest_base = mmap(NULL, guest_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (guest_base == MAP_FAILED) {
            rep.mmap_errno = errno;
            (void)write(pfd[1], &rep, sizeof(rep));
            close(pfd[1]);
            _exit(1);
        }

        rep.rss_before_kb = read_vm_rss_kb();
        rep.maps_before = count_proc_maps();

        uint64_t *lats = (uint64_t *)calloc((size_t)n_pages, sizeof(uint64_t));
        struct timespec total_t0, total_t1;
        clock_gettime(CLOCK_MONOTONIC, &total_t0);

        for (int i = 0; i < n_pages; i++) {
            off_t phys_off = (off_t)(i * 2) * 4096;
            void *va = (uint8_t *)guest_base + (size_t)i * 4096u;
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            void *m = mmap(va, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, shm_fd, phys_off);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (m == MAP_FAILED) {
                rep.mmap_errno = errno;
                break;
            }
            uint64_t dt = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000ULL +
                          (uint64_t)(t1.tv_nsec - t0.tv_nsec);
            if (lats) lats[rep.mapped_ok] = dt;
            rep.mapped_ok++;

            volatile uint32_t *p = (volatile uint32_t *)va;
            if (p[0] != (0xA5A50000u ^ (uint32_t)i) || p[1023] != (0x5A5A0000u + (uint32_t)i)) {
                rep.read_mismatch++;
            }
            p[1] = 0xC3C30000u ^ (uint32_t)i;
        }
        clock_gettime(CLOCK_MONOTONIC, &total_t1);
        rep.total_ns = (uint64_t)(total_t1.tv_sec - total_t0.tv_sec) * 1000000000ULL +
                       (uint64_t)(total_t1.tv_nsec - total_t0.tv_nsec);

        rep.rss_after_kb = read_vm_rss_kb();
        rep.maps_after = count_proc_maps();

        if (lats && rep.mapped_ok > 0) {
            qsort(lats, (size_t)rep.mapped_ok, sizeof(uint64_t), cmp_u64);
            rep.min_ns = lats[0];
            rep.p50_ns = lats[(size_t)rep.mapped_ok / 2];
            rep.p90_ns = lats[((size_t)rep.mapped_ok * 90) / 100];
            rep.p99_ns = lats[((size_t)rep.mapped_ok * 99) / 100];
            rep.max_ns = lats[rep.mapped_ok - 1];
        }
        free(lats);

        (void)write(pfd[1], &rep, sizeof(rep));
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);
    ProbeBReport rep;
    memset(&rep, 0, sizeof(rep));
    ssize_t rd = read(pfd[0], &rep, sizeof(rep));
    close(pfd[0]);
    int cst = 0;
    waitpid(pid, &cst, 0);

    if (rd != (ssize_t)sizeof(rep)) {
        probe_log(fp, "[B] child terminated abnormally status=0x%x", cst);
    } else {
        int parent_verify_err = 0;
        for (int i = 0; i < rep.mapped_ok; i++) {
            size_t phys_off = (size_t)(i * 2) * 4096u;
            volatile uint32_t *p = (volatile uint32_t *)(parent_pool + phys_off);
            if (p[1] != (0xC3C30000u ^ (uint32_t)i)) parent_verify_err++;
        }
        probe_log(fp, "[B] mapped=%d/%d errno=%d (%s) total=%.2f ms",
                  rep.mapped_ok, n_pages, rep.mmap_errno,
                  rep.mmap_errno ? strerror(rep.mmap_errno) : "ok",
                  (double)rep.total_ns / 1e6);
        probe_log(fp, "[B] mmap(MAP_FIXED) latency (us): min=%.2f p50=%.2f p90=%.2f p99=%.2f max=%.2f",
                  (double)rep.min_ns / 1e3, (double)rep.p50_ns / 1e3,
                  (double)rep.p90_ns / 1e3, (double)rep.p99_ns / 1e3,
                  (double)rep.max_ns / 1e3);
        probe_log(fp, "[B] zero-copy bidirectional verify: child_read_err=%d parent_read_err=%d",
                  rep.read_mismatch, parent_verify_err);
        probe_log(fp, "[B] VmRSS: before=%ld KiB after=%ld KiB delta=%ld KiB | maps VMA count: before=%d after=%d delta=%d",
                  rep.rss_before_kb, rep.rss_after_kb, rep.rss_after_kb - rep.rss_before_kb,
                  rep.maps_before, rep.maps_after, rep.maps_after - rep.maps_before);
    }

    munmap(parent_pool, pool_bytes);
    close(shm_fd);
    unlink(shm_path);
}

int starshell_arch_probe_run(const char *files_dir, const char *bundle_code_dir, FILE *log_fp) {
    run_probe_a(bundle_code_dir, log_fp);
    run_probe_b(files_dir, log_fp);
    return 0;
}

int starshell_stage1_probes_run(const char *files_dir, const char *bundle_code_dir) {
    if (!files_dir || !*files_dir) return -EINVAL;
    char log_path[PATH_MAX];
    snprintf(log_path, sizeof(log_path), "%s/stage1-probes.log", files_dir);
    FILE *fp = fopen(log_path, "w");
    probe_log(fp, "=== StarShell Stage-1 Probes START (pid=%d uid=%d) ===", (int)getpid(), (int)getuid());
    starshell_arch_probe_run(files_dir, bundle_code_dir, fp);
    starshell_seccomp_scan_run(fp);
    probe_log(fp, "=== StarShell Stage-1 Probes END ===");
    if (fp) fclose(fp);
    return 0;
}
