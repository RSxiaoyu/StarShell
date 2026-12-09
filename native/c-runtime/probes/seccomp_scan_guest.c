#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int is_skip_nr(int nr) {
    switch (nr) {
        case 22: case 72: case 73: case 81: case 93: case 94:
        case 98: case 101: case 115: case 129: case 130: case 131:
        case 133: case 137: case 139: case 142: case 220: case 435:
        case 441: case 449:
            return 1;
        default:
            return 0;
    }
}

int main(void) {
    int sigsys = 0, enosys = 0, eperm = 0, other_sig = 0, scanned = 0, skipped = 0;
    int sigsys_list[512], other_list[512], other_sigs[512];
    for (int nr = 0; nr <= 465; nr++) {
        if (is_skip_nr(nr)) { skipped++; continue; }
        scanned++;
        pid_t pid = fork();
        if (pid < 0) { fprintf(stderr, "fork failed at %d: %d\n", nr, errno); break; }
        if (pid == 0) {
            alarm(1);
            errno = 0;
            long rc = syscall(nr, -1L, 0L, 0L, 0L, 0L, 0L);
            int e = (rc < 0) ? errno : 0;
            _exit((e == ENOSYS) ? 101 : (e == EPERM) ? 102 : 0);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) < 0) continue;
        if (WIFSIGNALED(st)) {
            if (WTERMSIG(st) == SIGSYS) sigsys_list[sigsys++] = nr;
            else { other_list[other_sig] = nr; other_sigs[other_sig] = WTERMSIG(st); other_sig++; }
        } else if (WIFEXITED(st)) {
            if (WEXITSTATUS(st) == 101) enosys++;
            else if (WEXITSTATUS(st) == 102) eperm++;
        }
    }
    printf("SECCOMP_GUEST_SCAN scanned=%d skipped=%d sigsys=%d enosys=%d eperm=%d other_sig=%d\n",
           scanned, skipped, sigsys, enosys, eperm, other_sig);
    if (other_sig > 0) {
        printf("OTHER_SIG:");
        for (int i = 0; i < other_sig; i++) printf(" %d(sig%d)", other_list[i], other_sigs[i]);
        printf("\n");
    }
    if (sigsys > 0) {
        printf("SIGSYS_LIST:");
        for (int i = 0; i < sigsys; i++) printf(" %d", sigsys_list[i]);
        printf("\n");
    }
    return sigsys == 0 ? 0 : 1;
}
