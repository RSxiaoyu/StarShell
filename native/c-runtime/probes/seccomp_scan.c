#define _GNU_SOURCE
#include "probes.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern int OH_LOG_Print(int log_type, int level, unsigned int domain,
                        const char *tag, const char *fmt, ...);

static void scan_log(FILE *fp, const char *fmt, ...) {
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

static int is_skip_nr(int nr) {
    switch (nr) {
        case 22:  /* epoll_pwait */
        case 72:  /* pselect6 */
        case 73:  /* ppoll */
        case 81:  /* sync */
        case 93:  /* exit */
        case 94:  /* exit_group */
        case 98:  /* futex */
        case 101: /* nanosleep */
        case 115: /* clock_nanosleep */
        case 129: /* kill */
        case 130: /* tkill */
        case 131: /* tgkill */
        case 133: /* rt_sigsuspend */
        case 137: /* rt_sigtimedwait */
        case 139: /* rt_sigreturn */
        case 142: /* reboot */
        case 220: /* clone */
        case 435: /* clone3 */
        case 441: /* epoll_pwait2 */
        case 449: /* futex_waitv */
            return 1;
        default:
            return 0;
    }
}

static void log_nr_list(FILE *fp, const char *label, const int *nrs, int count) {
    char line[1024];
    int pos = snprintf(line, sizeof(line), "[C] %s (%d):", label, count);
    for (int i = 0; i < count; i++) {
        int needed = snprintf(NULL, 0, " %d", nrs[i]);
        if (pos + needed + 2 >= (int)sizeof(line)) {
            scan_log(fp, "%s", line);
            pos = snprintf(line, sizeof(line), "[C] %s (cont):", label);
        }
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " %d", nrs[i]);
    }
    scan_log(fp, "%s", line);
}

int starshell_seccomp_scan_run(FILE *log_fp) {
    scan_log(log_fp, "=== PROBE C: ARM64 syscall 0..465 seccomp scan (no prctl 0x6a6974) ===");

    int sigsys_nrs[512], sigsys_cnt = 0;
    int enosys_nrs[512], enosys_cnt = 0;
    int eperm_nrs[512], eperm_cnt = 0;
    int other_sig_nrs[512], other_sig_vals[512], other_sig_cnt = 0;
    int skipped = 0;
    int scanned = 0;

    for (int nr = 0; nr <= 465; nr++) {
        if (is_skip_nr(nr)) {
            skipped++;
            continue;
        }
        scanned++;
        pid_t pid = fork();
        if (pid < 0) {
            scan_log(log_fp, "[C] fork failed at nr=%d errno=%d", nr, errno);
            break;
        }
        if (pid == 0) {
            alarm(1);
            errno = 0;
            long rc = syscall(nr, -1L, 0L, 0L, 0L, 0L, 0L);
            int e = (rc < 0) ? errno : 0;
            _exit((e == ENOSYS) ? 101 : (e == EPERM) ? 102 : 0);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) < 0) {
            scan_log(log_fp, "[C] waitpid failed at nr=%d errno=%d", nr, errno);
            continue;
        }
        if (WIFSIGNALED(st)) {
            int sig = WTERMSIG(st);
            if (sig == SIGSYS) {
                sigsys_nrs[sigsys_cnt++] = nr;
            } else {
                other_sig_nrs[other_sig_cnt] = nr;
                other_sig_vals[other_sig_cnt] = sig;
                other_sig_cnt++;
            }
        } else if (WIFEXITED(st)) {
            int code = WEXITSTATUS(st);
            if (code == 101) {
                enosys_nrs[enosys_cnt++] = nr;
            } else if (code == 102) {
                eperm_nrs[eperm_cnt++] = nr;
            }
        }
    }

    scan_log(log_fp, "[C] summary: scanned=%d skipped=%d sigsys=%d enosys=%d eperm=%d other_sig=%d",
             scanned, skipped, sigsys_cnt, enosys_cnt, eperm_cnt, other_sig_cnt);
    log_nr_list(log_fp, "SIGSYS", sigsys_nrs, sigsys_cnt);
    log_nr_list(log_fp, "ENOSYS", enosys_nrs, enosys_cnt);
    log_nr_list(log_fp, "EPERM", eperm_nrs, eperm_cnt);
    for (int i = 0; i < other_sig_cnt; i++) {
        scan_log(log_fp, "[C] OTHER_SIGNAL nr=%d sig=%d (%s)",
                 other_sig_nrs[i], other_sig_vals[i], strsignal(other_sig_vals[i]));
    }
    return 0;
}
