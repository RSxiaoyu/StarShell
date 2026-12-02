#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include "../elfloader/elfloader.h"

extern char **environ;

static int env_has(char *const envp[], const char *key) {
    if (!envp) return 0;
    size_t key_len = strlen(key);
    for (int i = 0; envp[i]; i++) {
        if (strncmp(envp[i], key, key_len) == 0) return 1;
    }
    return 0;
}

#define RT_ENV_COUNT 17
static const char *const RT_ENV_KEYS[RT_ENV_COUNT] = {
    "STARSHELL_SYSROOT=",
    "STARSHELL_HOST_OPS=",
    "STARSHELL_GLIBC_DIR=",
    "LD_PRELOAD=",
    "LD_LIBRARY_PATH=",
    "LOCPATH=",
    "TMPDIR=",
    "SSL_CERT_FILE=",
    "STARSHELL_FAKE_ROOT=",
    "STARSHELL_PTY_SHM_FD=",
    "STARSHELL_WINSIZE_FILE=",
    "STARSHELL_TTY_FILE=",
    "STARSHELL_TTY_INODE=",
    "STARSHELL_TTY_EVENT_FD=",
    "STARSHELL_BIND_MOUNTS=",
    "GLIBC_TUNABLES=",
    "STARSHELL_FULL_SVC_REWRITE=",
};
static char g_rt_env[RT_ENV_COUNT][PATH_MAX * 4];
static int g_rt_env_have[RT_ENV_COUNT];

void starshell_rt_env_snapshot(void) {
    for (int i = 0; i < RT_ENV_COUNT; i++) {
        const char *key = RT_ENV_KEYS[i];
        size_t key_len = strlen(key);
        char name[64];
        snprintf(name, sizeof(name), "%s", key);
        name[key_len - 1] = '\0';
        const char *value = getenv(name);
        g_rt_env_have[i] = (value && *value) ? 1 : 0;
        if (g_rt_env_have[i]) {
            snprintf(g_rt_env[i], sizeof(g_rt_env[i]), "%s%s", key, value);
        }
    }
}

char **starshell_env_merge(char *const envp[]) {
    int n = 0;
    if (envp) {
        while (envp[n]) n++;
    }
    int missing[RT_ENV_COUNT];
    int extra = 0;
    for (int i = 0; i < RT_ENV_COUNT; i++) {
        missing[i] = g_rt_env_have[i] && !env_has(envp, RT_ENV_KEYS[i]);
        extra += missing[i];
    }
    if (extra == 0) return (char **)envp;

    char **out = (char **)calloc((size_t)n + (size_t)extra + 1, sizeof(char *));
    if (!out) return (char **)envp;
    for (int i = 0; i < n; i++) out[i] = envp[i];
    int j = n;
    for (int i = 0; i < RT_ENV_COUNT; i++) {
        if (!missing[i]) continue;
        char *item = (char *)malloc(strlen(g_rt_env[i]) + 1);
        if (!item) continue;
        strcpy(item, g_rt_env[i]);
        out[j++] = item;
    }
    out[j] = NULL;
    return out;
}

static int is_elf_file(const char *path, char *resolved_out, size_t cap) {
    if (!path) return 0;
    const char *use_path = path;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, use_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        char target[PATH_MAX];
        if (starshell_read_sidecar_host(path, target, sizeof(target)) == 0) {
            if (target[0] == '/') {
                snprintf(resolved_out, cap, "%s%s", starshell_guest_root(), target);
            } else {
                const char *slash = strrchr(path, '/');
                if (slash) {
                    snprintf(resolved_out, cap, "%.*s/%s", (int)(slash - path), path, target);
                } else {
                    snprintf(resolved_out, cap, "%s", target);
                }
            }
            use_path = resolved_out;
            fd = (int)syscall(SYS_openat, AT_FDCWD, use_path, O_RDONLY | O_CLOEXEC, 0);
        }
    } else {
        snprintf(resolved_out, cap, "%s", path);
    }
    if (fd < 0) return 0;
    unsigned char magic[4] = {0};
    ssize_t n = read(fd, magic, 4);
    close(fd);
    return (n == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
}

/* Invoked guest spelling of the execve() path, reported by the syscall gate
   right before the execve hook.  The gate resolves .starshell_sym sidecars, so
   without this the shim would only see the resolved target; a shebang script
   hands the interpreter this spelling, which is how tools dispatch on their own
   name (Debian's /usr/sbin/addgroup is a symlink to adduser). */
static _Thread_local char g_exec_name[PATH_MAX];
static _Thread_local int g_exec_name_valid;
static _Thread_local int g_script_depth;

void starshell_exec_name_hook(const char *guest_path) {
    if (!guest_path || guest_path[0] != '/') {
        g_exec_name_valid = 0;
        return;
    }
    snprintf(g_exec_name, sizeof(g_exec_name), "%s", guest_path);
    g_exec_name_valid = 1;
}

const char *starshell_exec_name_get(void) {
    return g_exec_name_valid ? g_exec_name : NULL;
}

static int exec_script(const char *host_path, int argc, char *const argv[], char *const envp[]) {
    if (g_script_depth >= 4) return -ELOOP;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, host_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -errno;
    char line[256];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n < 3 || line[0] != '#' || line[1] != '!') return -ENOEXEC;
    line[n] = '\0';
    char *p = line + 2;
    while (*p == ' ' || *p == '\t') p++;
    char *interp = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    /* Remember the delimiter before NUL-terminating the interpreter token.  We
       may only step past it when it really is whitespace: a truncated line or a
       bare "#!/bin/sh" ends on '\0' and advancing would read past the buffer. */
    char delimiter = *p;
    *p = '\0';
    char interp_arg[256] = {0};
    if (delimiter == ' ' || delimiter == '\t') {
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '\n' && *p != '\r') {
            char *arg_start = p;
            while (*p && *p != '\n' && *p != '\r' && *p != ' ' && *p != '\t') p++;
            *p = '\0';
            snprintf(interp_arg, sizeof(interp_arg), "%s", arg_start);
        }
    }
    if (!interp[0]) return -ENOEXEC;
    int new_argc = 0;
    char **new_argv = (char **)malloc(sizeof(char *) * (size_t)(argc + 4));
    if (!new_argv) return -ENOMEM;
    /* Hand the *guest* interpreter path back to execve: the syscall gate
       resolves .starshell_sym sidecars (e.g. /bin/sh -> dash) and only then
       gives the loader the real host file.  Mapping the interpreter to a
       literal host path here would defeat that (/usr/bin/sh is a sidecar, so
       the loader would fail with ENOENT for every "#!/bin/sh" script). */
    new_argv[new_argc++] = (char *)interp;
    if (interp_arg[0]) new_argv[new_argc++] = interp_arg;
    char script_guest[PATH_MAX];
    const char *invoked = starshell_exec_name_get();
    if (invoked) {
        snprintf(script_guest, sizeof(script_guest), "%s", invoked);
    } else {
        snprintf(script_guest, sizeof(script_guest), "%s", host_path);
        starshell_strip_guest_root(script_guest);
        if (argv && argv[0] && argv[0][0] == '/') {
            char argv_host[PATH_MAX];
            const char *mapped_argv = starshell_remap_sys_path(argv[0], argv_host, sizeof(argv_host));
            if (strcmp(argv[0], script_guest) != 0 &&
                syscall(SYS_faccessat, AT_FDCWD, mapped_argv, R_OK, 0) == 0) {
                snprintf(script_guest, sizeof(script_guest), "%s", argv[0]);
            }
        }
    }
    new_argv[new_argc++] = script_guest;
    for (int i = 1; i < argc; i++) new_argv[new_argc++] = argv[i];
    new_argv[new_argc] = NULL;
    /* Re-enter through execve(2) so the gate performs path virtualisation.  A
       successful exec never returns; a failure is reported like the kernel. */
    g_script_depth++;
    syscall(SYS_execve, interp, new_argv, envp);
    int rc = -errno;
    g_script_depth--;
    g_exec_name_valid = 0;
    free(new_argv);
    return rc;
}

long starshell_execve_gate(const char *pathname, char *const argv[], char *const envp[]) {
    if (!pathname || !*pathname) return -ENOENT;
    char mapped[PATH_MAX];
    pathname = starshell_remap_sys_path(pathname, mapped, sizeof(mapped));
    char resolved[PATH_MAX];
    resolved[0] = '\0';
    int argc = 0;
    while (argv && argv[argc]) argc++;
    char *const *use_env = starshell_env_merge(envp ? envp : environ);
    if (getenv("STARSHELL_EXEC_DBG")) {
        char cwd_dbg[PATH_MAX] = {0};
        getcwd(cwd_dbg, sizeof(cwd_dbg));
        dprintf(2, "[exec cwd=%s]", cwd_dbg);
        for (int i = 0; argv && argv[i]; i++) dprintf(2, " %s", argv[i]);
        dprintf(2, "\n");
    }
    if (is_elf_file(pathname, resolved, sizeof(resolved))) {
        int rc = starshell_elf_load_and_exec(resolved, argc, argv, use_env);
        dprintf(2, "[shim] loader rc=%d path=%s\n", rc, resolved);
        return rc < 0 ? rc : -ENOEXEC;
    }
    const char *script_path = resolved[0] ? resolved : pathname;
    int src = exec_script(script_path, argc, argv, use_env);
    return src < 0 ? src : -ENOEXEC;
}
#endif
