#ifndef STARSHELL_PROCMGR_H
#define STARSHELL_PROCMGR_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct starshell_session starshell_session_t;

/** Injects the app-private filesDir from ArkTS (`context.filesDir`) before spawning sessions. */
void starshell_set_files_dir(const char *files_dir);

/**
 * Spawns an interactive terminal session backed by a SoftPTY socketpair.
 * Child calls setsid(), attaches stdin/stdout/stderr to the slave fd,
 * sets TERM=xterm-256color, LINES/COLUMNS, and invokes `symbol_name(argc, argv)`.
 */
starshell_session_t *starshell_session_spawn(const char *so_path,
                                             const char *symbol_name,
                                             const char *const *argv,
                                             uint16_t cols,
                                             uint16_t rows);

/**
 * Spawns an interactive terminal session that runs a real guest ELF binary
 * (e.g. the staged Ubuntu `/usr/bin/bash`) through the STARShell elfloader
 * with the patched glibc + `libfs_shim_glibc.so`. Same SoftPTY/env setup as
 * `starshell_session_spawn`, minus the recovery-only applet dispatch.
 */
starshell_session_t *starshell_session_spawn_elf(const char *elf_path,
                                                 const char *const *argv,
                                                 uint16_t cols,
                                                 uint16_t rows);

/**
 * Experiment scaffolding: runs the staged guest bash on
 * `<sysroot>/usr/local/bin/starcheck.sh` in a forked child, streams its output to
 * hilog, and returns the guest exit code.  Blocking; call off the UI thread.
 */
int starshell_selftest_run(const char *files_dir, const char *sysroot);

/** Non-blocking read from SoftPTY master fd. Returns >0 bytes, 0 on EAGAIN, -1 on EOF/error. */
ssize_t starshell_session_read(starshell_session_t *sess, uint8_t *buf, size_t cap);

/**
 * Writes input bytes to the SoftPTY master fd. NEVER blocks.
 *
 * Translation happens first, then the translated bytes are written in a loop
 * that stops as soon as the non-blocking socket would block:
 *   - cooked ISIG: 0x03/0x1c/0x1a deliver SIGINT/SIGQUIT/SIGTSTP and are dropped
 *     (SIGINT is broadcast to the session, the other two skip the shell leader so
 *     that the shell survives and can fg/bg the stopped job);
 *   - ICRNL (independent of ICANON): '\r' becomes '\n';
 *   - VEOF (0x04) is always forwarded: the socketpair soft PTY cannot express a
 *     transient zero-length read, so line editors handle ^D themselves.
 *
 * Return value is the number of *input* bytes consumed, in [0, len]:
 *   - >0: that many bytes of `buf` were accepted; drop them and submit the
 *         remaining tail again on the next call.
 *   -  0: the peer is currently full (EAGAIN); nothing was consumed. Wait for
 *         POLLOUT on starshell_session_fd() and retry, or keep the tail queued.
 *   - -1: fatal error with errno set (EPIPE, ECONNRESET, EBADF, ...). The
 *         session is unusable and must be closed. SIGPIPE is never raised.
 * Note that consumed may exceed the number of bytes physically written when
 * VINTR/VQUIT/VSUSP bytes were translated into signals (they produce no output
 * byte).
 */
ssize_t starshell_session_write(starshell_session_t *sess, const uint8_t *buf, size_t len);

/** Updates tracked terminal dimensions and sends SIGWINCH to child process group. */
int starshell_session_resize(starshell_session_t *sess, uint16_t cols, uint16_t rows);

/** Sends a POSIX signal (e.g. SIGINT, SIGTERM) to the child process group. */
int starshell_session_signal(starshell_session_t *sess, int sig);

/** Returns the SoftPTY master file descriptor for poll/select, or -1 if closed. */
int starshell_session_fd(starshell_session_t *sess);

/** Non-blocking reap of an exited child. Returns 1 when reaped, 0 while still running. */
int starshell_session_reap(starshell_session_t *sess);

/** Closes SoftPTY master fd, terminates the child (SIGTERM -> bounded wait -> SIGKILL), reaps, and frees. */
void starshell_session_close(starshell_session_t *sess);

#ifdef __cplusplus
}
#endif

#endif /* STARSHELL_PROCMGR_H */
