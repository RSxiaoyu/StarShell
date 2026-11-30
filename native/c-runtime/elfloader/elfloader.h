#ifndef STARSHELL_ELFLOADER_H
#define STARSHELL_ELFLOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uintptr_t entry;
    uintptr_t phdr;
    uint16_t phent;
    uint16_t phnum;
    uintptr_t interp_base;
    uintptr_t load_bias;
} starshell_elf_info_t;

/**
 * Loads an AArch64 ELF64 binary (and optional PT_INTERP dynamic linker)
 * purely via anonymous mmap + pread (zero file-backed PROT_EXEC mmap).
 * Flushes AArch64 I-cache via `dc cvau` / `ic ivau` before transfer.
 *
 * Returns 0 on success, or negative errno on failure.
 */
int starshell_elf_load_and_exec(const char *elf_path,
                                int argc,
                                char *const argv[],
                                char *const envp[]);

/**
 * Emulates the kernel's execve() signal reset (handlers -> default except
 * SIG_IGN, mask cleared, alternate stack disabled).  Uses the raw
 * rt_sigaction syscall with the kernel struct layout: libc's sigaction()/
 * signal() wrappers take glibc's abort rwlock for SIGABRT, which a
 * posix_spawn child inherits read-locked from its suspended parent, so the
 * public wrapper would deadlock the child before it can run the guest.
 */
void starshell_reset_signal_state_for_exec(void);

/** Assembly trampoline in guest_switch.S: sets sp = stack_top and branches to entry. */
_Noreturn void starshell_guest_switch(uintptr_t entry, uintptr_t stack_top);

#ifdef __cplusplus
}
#endif

#endif /* STARSHELL_ELFLOADER_H */
