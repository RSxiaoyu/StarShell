#ifndef STARSHELL_STATIC_GATE_H
#define STARSHELL_STATIC_GATE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__)
#define STARSHELL_GATE_VIS __attribute__((visibility("hidden")))
#else
#define STARSHELL_GATE_VIS
#endif

/* Allocates the per-call gate stack pool and installs the static gate hooks.
 * Idempotent.  Returns 0 on success, negative errno otherwise. */
STARSHELL_GATE_VIS int starshell_static_gate_init(void);

/* Points the gate's environment lookups at the guest-stack envp that the
 * loader just built; also drops the cached sysroot view. */
STARSHELL_GATE_VIS void starshell_static_gate_set_env(char *const envp[]);

/* Assembly entry reached by every rewritten svc site.  x17 = the per-site
 * stub's normal-register-restore address; sp = guest sp - 32 with the guest
 * x16/x17/x18/x30 spilled at [sp]. */
STARSHELL_GATE_VIS void starshell_static_gate_entry(void);

/* C half of the gate: the same dispatcher the patched glibc uses. */
STARSHELL_GATE_VIS long starshell_static_gate_c(long nr, long a0, long a1,
                                                long a2, long a3, long a4,
                                                long a5, uintptr_t frame);

/* Gate-stack pool state consumed by static_gate_entry.S (LSE bitmap). */
extern STARSHELL_GATE_VIS uint64_t starshell_static_gate_bitmap[];
extern STARSHELL_GATE_VIS void *starshell_static_gate_pool_base;

#ifdef __cplusplus
}
#endif

#endif /* STARSHELL_STATIC_GATE_H */
