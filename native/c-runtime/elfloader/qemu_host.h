#ifndef STARSHELL_QEMU_HOST_H
#define STARSHELL_QEMU_HOST_H

/*
 * ABI between the in-process ELF loader (elfloader.c) and the optional
 * AArch64 user-mode emulator.  A pure static ELF (no PT_INTERP) is dispatched
 * to this library from inside the already-forked guest child; the host parent
 * process never opens it.
 *
 * Contract:
 *   - The library is loaded with dlopen(STARSHELL_QEMU_LIB, RTLD_NOW|RTLD_LOCAL).
 *   - Its exported entry STARSHELL_QEMU_ENTRY runs the guest described by
 *     guest_path/guest_argv/guest_envp against the supplied host ops.  Like
 *     qemu linux-user, a successful run ends through exit_group() and does not
 *     return; only an early initialization failure returns, as a negative errno.
 *   - ops->exec_native lets the emulator hand an image back to the native
 *     loader (successful exec does not return; negative errno on failure).
 */

#define STARSHELL_QEMU_LIB   "libqemu_aarch64.so"
#define STARSHELL_QEMU_ENTRY "starshell_qemu_aarch64_main"

#ifdef __cplusplus
extern "C" {
#endif

/* Kernel termios layout (linux/termios.h, NCCS == 19).  qemu converts guest
 * termios structs into this layout before calling tty_ioctl(). */
struct starshell_tty_termios {
    unsigned int c_iflag;
    unsigned int c_oflag;
    unsigned int c_cflag;
    unsigned int c_lflag;
    unsigned char c_line;
    unsigned char c_cc[19];
};

struct starshell_tty_winsize {
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};

typedef struct starshell_qemu_host_ops {
    /* Native exec of a guest ELF: returns negative errno on failure, and does
       not return when the image was loaded and control transferred.  NULL
       selects the global QEMU mode: every execve() image is loaded in-process
       by qemu's loader_exec(). */
    int (*exec_native)(const char *guest_path, char *const argv[], char *const envp[]);
    /* Diagnostic sink; the message is a NUL-terminated string. */
    void (*log)(const char *msg);
    /* Soft-PTY termios/window-size ioctl emulation.  Returns 0 when handled. */
    int (*tty_ioctl)(int fd, unsigned long request, void *arg);
} starshell_qemu_host_ops;

typedef int (*starshell_qemu_main_fn)(const char *guest_path,
                                      char *const guest_argv[],
                                      char *const guest_envp[],
                                      const starshell_qemu_host_ops *ops);

#ifdef __cplusplus
}
#endif


/*
 * Cross-namespace host bridge.
 *
 * The guest-side (glibc) shim runs in a guest process whose real host C
 * library is the OHOS musl; libqemu_aarch64.so is built against that musl and
 * cannot be loaded by the guest glibc loader.  The musl-side runtime therefore
 * publishes a small descriptor through STARSHELL_HOST_OPS=<ptr-hex>:<cookie-hex>
 * while setting up the guest child.  The cookie is a getrandom() value created
 * once per process at publish time (there is no compile-time magic constant);
 * the publisher writes it into ops->magic and the consumer validates it before
 * using the descriptor.  The guest shim switches TPIDR_EL0 to the musl thread
 * pointer and calls run_static() from there; the emulator then runs entirely
 * on the OHOS side while the process keeps the exec() semantics (same pid).
 */
#define STARSHELL_HOST_OPS_ENV   "STARSHELL_HOST_OPS"

typedef struct starshell_host_ops {
    unsigned long long magic;
    unsigned long musl_tp;
    int (*run_static)(const struct starshell_host_ops *self,
                      const char *guest_path,
                      char *const argv[], char *const envp[]);
    starshell_qemu_host_ops qemu_ops;
} starshell_host_ops;

/* musl side: initialize the descriptor with a fresh random cookie and publish
   it into the environment (called by the parent before fork()). */
void starshell_host_ops_publish(void);

/* glibc side: return the descriptor published in the guest environment.
   The value is parsed and validated exactly once (including the random cookie),
   then STARSHELL_HOST_OPS is removed from the guest environment so guest
   programs cannot observe or reuse the host pointer. */
const struct starshell_host_ops *starshell_host_ops_get(void);

/* musl side: run a pure static ELF directly (initial program from procmgr). */
int starshell_qemu_host_dispatch(const char *guest_path, int argc,
                                 char *const argv[], char *const envp[]);

/* musl side: global QEMU mode (no native loader).  Runs any guest program in
   the emulator; execve() images stay in-process (ops->exec_native == NULL). */
int starshell_qemu_global_dispatch(const char *guest_path, int argc,
                                   char *const argv[], char *const envp[]);

/* Preload libqemu_aarch64.so in a single-threaded launcher before fork() so
   spawned sessions share relocated code/GOT pages via COW. */
int starshell_qemu_library_preload(void);

/* glibc side: dispatch a pure static ELF through the published musl runtime.
   Returns a negative errno only when the bridge is unavailable. */
int starshell_qemu_guest_dispatch(const char *host_elf_path, int argc,
                                  char *const argv[], char *const envp[]);

#endif /* STARSHELL_QEMU_HOST_H */