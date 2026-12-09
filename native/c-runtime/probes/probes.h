#ifndef STARSHELL_STAGE1_PROBES_H
#define STARSHELL_STAGE1_PROBES_H

#include <stdio.h>

/* Run Probe A (AOT .so loading gate) and Probe B (UML shared page pool).
 * Writes structured logs to hilog (tag StarShellProbe) and log_fp if non-NULL.
 * Returns 0 on completion (even if individual sub-probes report blocked/failed). */
int starshell_arch_probe_run(const char *files_dir, const char *bundle_code_dir, FILE *log_fp);

/* Run Probe C: ARM64 syscall 0..465 seccomp/ENOSYS/EPERM scan.
 * Writes structured logs to hilog (tag StarShellProbe) and log_fp if non-NULL. */
int starshell_seccomp_scan_run(FILE *log_fp);

/* Convenience entrypoint: runs all Stage-1 probes, writes <files_dir>/stage1-probes.log
 * and streams to hilog. */
int starshell_stage1_probes_run(const char *files_dir, const char *bundle_code_dir);

#endif
