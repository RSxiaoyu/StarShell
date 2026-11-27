#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../procmgr/caps.h"
#include "../elfloader/elfloader.h"

extern char **environ;
typedef int (*starshell_applet_fn)(int argc, char **argv);
typedef int (*starshell_qemu_fn)(int argc, char **argv, char **envp);
typedef int (*orig_execve_fn)(const char *, char *const *, char *const *);

static const char *base_name(const char *path) {
    if (!path) return "";
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int dispatch_so(const char *so_name, const char *sym_name, char *const argv[]) {
    void *handle = dlopen(so_name, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        dprintf(STDERR_FILENO, "starshell: dlopen(%s): %s\n", so_name, dlerror());
        _exit(127);
    }
    starshell_applet_fn fn = (starshell_applet_fn)dlsym(handle, sym_name);
    if (!fn) {
        dprintf(STDERR_FILENO, "starshell: dlsym(%s): %s\n", sym_name, dlerror());
        _exit(127);
    }
    int argc = 0;
    while (argv && argv[argc]) argc++;
    optind = 1;
    int rc = fn(argc, (char **)argv);
    fflush(NULL);
    _exit(rc);
}

static int is_toybox_cmd(const char *cmd) {
    static const char *const cmds[] = {
        "ls", "cat", "grep", "egrep", "fgrep", "ps", "env", "printenv", "mkdir", "rm",
        "rmdir", "cp", "mv", "ln", "chmod", "chown", "touch", "head", "tail", "wc",
        "sort", "uniq", "cut", "tr", "sed", "find", "xargs", "which", "uname", "id",
        "date", "sleep", "usleep", "clear", "reset", "stat", "readlink", "basename",
        "dirname", "realpath", "mktemp", "gzip", "gunzip", "zcat", "tar", "md5sum",
        "sha256sum", "base64", "free", "df", "du", "kill", "killall", "pidof", "seq",
        "hostname", "timeout", "toybox", "printf", "awk", "tee", "test", "[", "expr", NULL
    };
    for (int i = 0; cmds[i]; i++) {
        if (strcmp(cmd, cmds[i]) == 0) return 1;
    }
    return 0;
}

__attribute__((visibility("default")))
int execve(const char *pathname, char *const argv[], char *const envp[]) {
    const char *cmd = base_name(pathname);
    /* Recovery shell only: the bundled applets exist for the no-rootfs fallback.
       The normal session runs the real rootfs bash, so nothing here may shadow
       rootfs binaries (apt/ssh/ls/... all resolve to the guest rootfs). */
    if (getenv("STARSHELL_RECOVERY")) {
        if (strcmp(cmd, "ssh") == 0 || strcmp(cmd, "dbclient") == 0) {
            dispatch_so("libsshcore.so", "starshell_ssh_main", argv);
        }
        if (is_toybox_cmd(cmd)) {
            dispatch_so("libtoybox.so", "starshell_toybox_main", argv);
        }
    }

    /* Route guest ELF binaries (e.g. Ubuntu arm64 binaries in sysroot) via qemu-user (TCI) */
    if (pathname) {
        int fd = (int)syscall(SYS_openat, AT_FDCWD, pathname, O_RDONLY | O_CLOEXEC, 0);
        if (fd >= 0) {
            unsigned char magic[4] = {0};
            ssize_t n = read(fd, magic, 4);
            close(fd);
            if (n == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') {
                const char *sysroot = getenv("STARSHELL_SYSROOT");
                if (!sysroot || !*sysroot) {
                    sysroot = "/data/storage/el2/base/haps/entry/files/sysroot";
                }
                int argc = 0;
                while (argv && argv[argc]) argc++;

                /* Route A (native speed): elfloader + patched glibc 2.39 when prctl-rwx/rx is available */
                static int cached_jit = -1;
                if (cached_jit < 0) {
                    cached_jit = starshell_probe_caps().can_jit_rwx ? 1 : 0;
                }
                if (cached_jit == 1) {
                    char ld_path[1024];
                    char ld_preload[512];
                    snprintf(ld_path, sizeof(ld_path),
                             "LD_LIBRARY_PATH=%s/lib:%s/lib/aarch64-linux-gnu:%s/usr/lib:%s/usr/lib/aarch64-linux-gnu",
                             sysroot, sysroot, sysroot, sysroot);
                    snprintf(ld_preload, sizeof(ld_preload),
                             "LD_PRELOAD=%s/lib/libfs_shim_glibc.so", sysroot);
                    char *const *src_env = envp ? envp : environ;
                    int envc = 0;
                    while (src_env && src_env[envc]) envc++;
                    char **native_env = (char **)calloc((size_t)envc + 3, sizeof(char *));
                    if (native_env) {
                        int j = 0;
                        for (int i = 0; i < envc; i++) {
                            if (strncmp(src_env[i], "LD_LIBRARY_PATH=", 16) != 0 &&
                                strncmp(src_env[i], "LD_PRELOAD=", 11) != 0) {
                                native_env[j++] = src_env[i];
                            }
                        }
                        native_env[j++] = ld_path;
                        native_env[j++] = ld_preload;
                        native_env[j] = NULL;
                        int erc = starshell_elf_load_and_exec(pathname, argc, argv, native_env);
                        for (int k = 0; k < envc; k++) {
                            if (strncmp(src_env[k], "STARSHELL_ELF_DBG=", 18) == 0) {
                                dprintf(STDERR_FILENO, "[exec_shim] elfloader(%s) rc=%d\n", pathname, erc);
                                break;
                            }
                        }
                        free(native_env);
                    }
                }

                /* Route B (fallback): qemu-user (TCI) */
                void *handle = dlopen("libqemu_aarch64.so", RTLD_NOW | RTLD_LOCAL);
                if (!handle) {
                    dprintf(STDERR_FILENO, "starshell: dlopen(libqemu_aarch64.so): %s\n", dlerror());
                    _exit(127);
                }
                starshell_qemu_fn qmain = (starshell_qemu_fn)dlsym(handle, "starshell_qemu_main");
                if (!qmain) {
                    dprintf(STDERR_FILENO, "starshell: dlsym(starshell_qemu_main): %s\n", dlerror());
                    _exit(127);
                }
                /* qemu-aarch64 -L <sysroot> -E LD_LIBRARY_PATH=... <pathname> <args...> */
                int qargc = 6 + (argc > 1 ? argc - 1 : 0);
                char **qargv = (char **)calloc((size_t)qargc + 1, sizeof(char *));
                if (!qargv) _exit(127);
                qargv[0] = (char *)"qemu-aarch64";
                qargv[1] = (char *)"-L";
                qargv[2] = (char *)sysroot;
                qargv[3] = (char *)"-E";
                qargv[4] = (char *)"LD_LIBRARY_PATH=/lib:/lib/aarch64-linux-gnu:/usr/lib:/usr/lib/aarch64-linux-gnu";
                qargv[5] = (char *)pathname;
                for (int i = 1; i < argc; i++) {
                    qargv[5 + i] = argv[i];
                }
                qargv[5 + (argc > 1 ? argc : 1)] = NULL;
                int actual_argc = 0;
                while (qargv[actual_argc]) actual_argc++;
                int rc = qmain(actual_argc, qargv, (char *const *)(envp ? envp : environ));
                fflush(NULL);
                _exit(rc);
            }
        }
    }

    orig_execve_fn real_execve = (orig_execve_fn)dlsym(RTLD_NEXT, "execve");
    if (real_execve) {
        return real_execve(pathname, argv, envp);
    }
    errno = ENOENT;
    return -1;
}
