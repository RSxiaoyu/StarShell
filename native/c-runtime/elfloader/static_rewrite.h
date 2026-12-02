#ifndef STARSHELL_STATIC_REWRITE_H
#define STARSHELL_STATIC_REWRITE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <elf.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__)
#define STARSHELL_REWRITE_VIS __attribute__((visibility("hidden")))
#else
#define STARSHELL_REWRITE_VIS
#endif

/* Rewrites every 4-byte-aligned `svc #0` in the executable sections of a pure
 * static ELF (no PT_INTERP) into `b <nearby stub>`, where the stub spills four
 * scratch registers and branches to starshell_static_gate_entry().
 *
 * fd/ehdr/phdrs describe the image; load_bias/min_vaddr/max_vaddr place it in
 * memory; the image must still be writable (the caller delays the final
 * mprotect until after this returns).  All stubs are allocated and written
 * before the first site is patched: on failure nothing is patched and the
 * whole exec can be rejected.  Returns the number of patched sites (>= 0) or
 * a negative errno.  No-op (0) on non-AArch64 builds. */
STARSHELL_REWRITE_VIS int starshell_static_rewrite(int fd, const Elf64_Ehdr *ehdr,
                             const Elf64_Phdr *phdrs, uintptr_t load_bias,
                             uintptr_t min_vaddr, uintptr_t max_vaddr,
                             void *mapped_base, size_t mapped_span);

/* Rewrites every 4-byte-aligned `svc #0` in a writable memory range
 * [start, end) (e.g. a dynamically loaded .so segment) into `b <nearby stub>`,
 * and tracks the allocated stub chunks under [start, end) for munmap cleanup.
 * Returns >= 0 (patched site count) or negative errno. */
STARSHELL_REWRITE_VIS int starshell_rewrite_range(uintptr_t start, uintptr_t end);

/* Cached variant of starshell_rewrite_range() for file-backed PROT_EXEC
 * mappings at (fd, file_off) mapped into writable [start, start + len).
 * Keys the persistent .svc_cache on (st_dev, st_ino, file_off, len). */
STARSHELL_REWRITE_VIS int starshell_rewrite_range_cached(int fd, off_t file_off,
                                                       uintptr_t start, size_t len);

/* Releases any dynamic stub chunks whose owner range is fully unmapped by
 * [start, end). */
STARSHELL_REWRITE_VIS void starshell_rewrite_on_munmap(uintptr_t start, uintptr_t end);

/* Sets the host sysroot path used to persist per-inode `svc #0` offset caches
 * under <sysroot>/tmp/. */
STARSHELL_REWRITE_VIS void starshell_static_rewrite_set_sysroot(const char *sysroot);

#ifdef __cplusplus
}
#endif

#endif /* STARSHELL_STATIC_REWRITE_H */
