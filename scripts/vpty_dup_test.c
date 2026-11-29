/* Regression: a vpty slave duplicated to a high fd must stay a tty, and a */
/* blocked canonical read must surface EINTR instead of being retried.      */
/* Build: zig cc -target aarch64-linux-gnu.2.39 -O2 -o vpty_dup_test \       */
/*        scripts/vpty_dup_test.c                                          */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t g_alarmed;

static void on_alarm(int sig) {
    (void)sig;
    g_alarmed = 1;
}

int main(void) {
    int master = -1, slave = -1;
    if (openpty(&master, &slave, NULL, NULL, NULL) != 0) {
        printf("VPty_OPENPTY_FAIL errno=%d\n", errno);
        return 2;
    }
    int high = fcntl(slave, F_DUPFD_CLOEXEC, 61);
    if (high < 0) {
        printf("VPty_DUP_FAIL errno=%d\n", errno);
        return 2;
    }
    struct termios t;
    int get_rc = tcgetattr(high, &t);
    int get_errno = errno;
    int set_rc = tcsetattr(high, TCSANOW, &t);
    int set_errno = errno;
    int tty_rc = isatty(high);
    int tty_errno = errno;
    printf("VPty_DUP slave=%d high=%d get=%d/%d set=%d/%d isatty=%d/%d\n",
           slave, high, get_rc, get_errno, set_rc, set_errno, tty_rc, tty_errno);
    int vpty_ok = get_rc == 0 && set_rc == 0 && tty_rc == 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* no SA_RESTART */
    sigaction(SIGALRM, &sa, NULL);
    alarm(1);
    errno = 0;
    char byte = 0;
    ssize_t read_rc = read(STDIN_FILENO, &byte, 1);
    int read_errno = errno;
    alarm(0);
    printf("EINTR_READ rc=%zd errno=%d alarmed=%d\n", read_rc, read_errno,
           (int)g_alarmed);
    int intr_ok = read_rc == -1 && read_errno == EINTR && g_alarmed;
    printf("VTEST_RESULT vpty=%s eintr=%s\n",
           vpty_ok ? "PASS" : "FAIL", intr_ok ? "PASS" : "FAIL");
    return (vpty_ok && intr_ok) ? 0 : 1;
}
