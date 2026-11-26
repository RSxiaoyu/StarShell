#ifndef STARSHELL_PROCMGR_H
#define STARSHELL_PROCMGR_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct starshell_session starshell_session_t;

/**
 * Minimal Milestone 2 verification:
 * Forks a child process, redirects stdout/stderr to a pipe,
 * dlopen()s `so_path`, resolves `symbol_name`, invokes `int fn(int argc, char **argv)`,
 * and captures its output into `out_buf`.
 */
int starshell_probe_fork_dlopen(const char *so_path,
                                const char *symbol_name,
                                char *out_buf,
                                size_t out_cap);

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

/** Non-blocking read from SoftPTY master fd. Returns >0 bytes, 0 on EAGAIN, -1 on EOF/error. */
ssize_t starshell_session_read(starshell_session_t *sess, uint8_t *buf, size_t cap);

/** Writes input bytes to SoftPTY master fd. */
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
