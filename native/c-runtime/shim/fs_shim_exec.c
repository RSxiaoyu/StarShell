#include "fs_shim_internal.h"

#ifdef STARSHELL_GLIBC_EXEC
#include <dirent.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/wait.h>
#include "../elfloader/elfloader.h"

extern char **environ;
typedef int (*orig_execve_fn)(const char *, char *const *, char *const *);

static int env_has(const char *const envp[], const char *key) {
    if (!envp) return 0;
    size_t key_len = strlen(key);
    for (int i = 0; envp[i]; i++) {
        if (strncmp(envp[i], key, key_len) == 0) return 1;
    }
    return 0;
}

#define RT_ENV_COUNT 7
static const char *const RT_ENV_KEYS[RT_ENV_COUNT] = {
    "STARSHELL_SYSROOT=",
    "STARSHELL_GLIBC_DIR=",
    "LD_PRELOAD=",
    "LD_LIBRARY_PATH=",
    "LOCPATH=",
    "TMPDIR=",
    "SSL_CERT_FILE=",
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

char **starshell_env_merge(const char *const envp[]) {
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

static const char *remap_shell_path(const char *path) {
    if (path && (strcmp(path, "/bin/sh") == 0 || strcmp(path, "/usr/bin/sh") == 0)) {
        const char *sh = getenv("SHELL");
        if (sh && *sh) return sh;
        static char sh_buf[PATH_MAX];
        snprintf(sh_buf, sizeof(sh_buf), "%s/bin/sh", starshell_guest_root());
        return sh_buf;
    }
    return path;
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

static int exec_script(const char *host_path, int argc, char *const argv[], char *const envp[]) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, host_path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    char line[256];
    ssize_t n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n < 3 || line[0] != '#' || line[1] != '!') return -1;
    line[n] = '\0';
    char *p = line + 2;
    while (*p == ' ' || *p == '\t') p++;
    char *interp = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
    char *rest = p;
    int has_nl = (*rest == '\n');
    *rest = '\0';
    p = rest + 1;
    char interp_arg[256] = {0};
    if (!has_nl) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '\n') {
            char *arg_start = p;
            while (*p && *p != '\n' && *p != ' ' && *p != '\t') p++;
            *p = '\0';
            snprintf(interp_arg, sizeof(interp_arg), "%s", arg_start);
        }
    }
    if (!interp[0]) return -1;
    char host_interp[PATH_MAX];
    const char *mapped = starshell_remap_sys_path(interp, host_interp, sizeof(host_interp));
    if (syscall(SYS_faccessat, AT_FDCWD, mapped, R_OK, 0) != 0) {
        const char *slash = strrchr(interp, '/');
        snprintf(host_interp, sizeof(host_interp), "%s/usr/bin/%s", starshell_guest_root(),
                 slash ? slash + 1 : interp);
        mapped = host_interp;
        if (syscall(SYS_faccessat, AT_FDCWD, mapped, R_OK, 0) != 0) return -1;
    }
    int new_argc = 0;
    char **new_argv = (char **)malloc(sizeof(char *) * (size_t)(argc + 4));
    if (!new_argv) return -1;
    new_argv[new_argc++] = (char *)mapped;
    if (interp_arg[0]) new_argv[new_argc++] = interp_arg;
    char script_guest[PATH_MAX];
    snprintf(script_guest, sizeof(script_guest), "%s", host_path);
    starshell_strip_guest_root(script_guest);
    new_argv[new_argc++] = script_guest;
    for (int i = 1; i < argc; i++) new_argv[new_argc++] = argv[i];
    new_argv[new_argc] = NULL;
    int rc = starshell_elf_load_and_exec(mapped, new_argc, new_argv, envp);
    free(new_argv);
    return rc;
}

struct shim_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static void remove_tree_host(const char *path) {
    struct stat st;
    if (syscall(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) < 0) return;
    if (S_ISDIR(st.st_mode)) {
        int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        if (fd >= 0) {
            char buf[8192];
            for (;;) {
                long n = syscall(SYS_getdents64, fd, buf, sizeof(buf));
                if (n <= 0) break;
                for (long off = 0; off < n;) {
                    struct shim_dirent64 *d = (struct shim_dirent64 *)(buf + off);
                    off += d->d_reclen;
                    if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) continue;
                    char child[PATH_MAX];
                    snprintf(child, sizeof(child), "%s/%s", path, d->d_name);
                    remove_tree_host(child);
                }
            }
            close(fd);
        }
        syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR);
    } else {
        syscall(SYS_unlinkat, AT_FDCWD, path, 0);
    }
    char sidecar[PATH_MAX];
    if (starshell_make_sidecar_path(path, sidecar, sizeof(sidecar)) == 0) {
        syscall(SYS_unlinkat, AT_FDCWD, sidecar, 0);
    }
}

static int dpkg_cleanup_rm(int argc, char *const argv[]) {
    if (argc < 2) return 0;
    const char *base = strrchr(argv[0] ? argv[0] : "", '/');
    base = base ? base + 1 : (argv[0] ? argv[0] : "");
    if (strcmp(base, "rm") != 0) return 0;
    int has_dpkg_new = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i] && strstr(argv[i], ".dpkg-new")) { has_dpkg_new = 1; break; }
    }
    if (!has_dpkg_new) return 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!arg || arg[0] == '-' || !strstr(arg, ".dpkg-new")) continue;
        char host[PATH_MAX];
        const char *mapped = starshell_guest_to_host_raw(arg, host, sizeof(host));
        remove_tree_host(mapped);
    }
    return 1;
}

static int is_fake_ok_tool(const char *p) {
    if (!p) return 0;
    if (strstr(p, "/debconf/frontend") != NULL) return 1;
    const char *base = strrchr(p, '/');
    base = base ? base + 1 : p;
    static const char *const tools[] = {
        "ldconfig", "ldconfig.real", "groupadd", "useradd", "groupdel", "userdel",
        "groupmod", "usermod", "chgrp", "chown", "update-ca-certificates", "install-info",
        "addgroup", "adduser", "delgroup", "deluser",
        "py3compile", "pycompile", "py3clean", "pypy3compile",
        "update-alternatives",
    };
    for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]); i++) {
        if (strcmp(base, tools[i]) == 0) return 1;
    }
    return 0;
}

__attribute__((visibility("default")))
int execve(const char *pathname, char *const argv[], char *const envp[]) {
    if (is_fake_ok_tool(pathname)) _exit(0);
    {
        int argc0 = 0;
        while (argv && argv[argc0]) argc0++;
        if (dpkg_cleanup_rm(argc0, argv)) _exit(0);
    }
    pathname = remap_shell_path(pathname);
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
        dprintf(2, "[shim] loader rc=%d errno=%d path=%s\n", rc, errno, resolved);
    } else {
        const char *script_path = resolved[0] ? resolved : pathname;
        int src = exec_script(script_path, argc, argv, use_env);
        if (src == 0) return 0;
    }
    orig_execve_fn real_execve = (orig_execve_fn)dlsym(RTLD_NEXT, "execve");
    return real_execve ? real_execve(pathname, argv, envp) : -1;
}

__attribute__((visibility("default")))
pid_t vfork(void) {
    return fork();
}

__attribute__((visibility("default")))
int execv(const char *pathname, char *const argv[]) {
    return execve(pathname, argv, environ);
}

__attribute__((visibility("default")))
int execvpe(const char *file, char *const argv[], char *const envp[]) {
    if (!file) { errno = ENOENT; return -1; }
    if (strchr(file, '/')) return execve(file, argv, envp);
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/bin:/usr/bin";
    char *copy = strdup(path_env);
    if (!copy) { errno = ENOMEM; return -1; }
    char cand[PATH_MAX];
    for (char *p = strtok(copy, ":"); p; p = strtok(NULL, ":")) {
        if (*p == '\0') continue;
        snprintf(cand, sizeof(cand), "%s/%s", p, file);
        execve(cand, argv, envp);
        if (errno != ENOENT && errno != ENOTDIR && errno != EPERM) break;
    }
    free(copy);
    return -1;
}

__attribute__((visibility("default")))
int execvp(const char *file, char *const argv[]) {
    return execvpe(file, argv, environ);
}

static int build_va_argv(const char *arg0, va_list ap, char ***argv_out, char ***envp_out, int has_envp) {
    size_t cap = 16, n = 0;
    char **argv = (char **)malloc(cap * sizeof(char *));
    if (!argv) { errno = ENOMEM; return -1; }
    argv[n++] = (char *)arg0;
    while (1) {
        char *a = va_arg(ap, char *);
        if (n + 1 >= cap) {
            cap *= 2;
            char **tmp = (char **)realloc(argv, cap * sizeof(char *));
            if (!tmp) { free(argv); errno = ENOMEM; return -1; }
            argv = tmp;
        }
        argv[n++] = a;
        if (!a) break;
    }
    *argv_out = argv;
    if (has_envp && envp_out) {
        *envp_out = va_arg(ap, char **);
    }
    return 0;
}

__attribute__((visibility("default")))
int execl(const char *pathname, const char *arg, ...) {
    char **argv = NULL;
    va_list ap;
    va_start(ap, arg);
    int rc = build_va_argv(arg, ap, &argv, NULL, 0);
    va_end(ap);
    if (rc != 0) return -1;
    int ret = execve(pathname, argv, environ);
    int saved = errno;
    free(argv);
    errno = saved;
    return ret;
}

__attribute__((visibility("default")))
int execlp(const char *file, const char *arg, ...) {
    char **argv = NULL;
    va_list ap;
    va_start(ap, arg);
    int rc = build_va_argv(arg, ap, &argv, NULL, 0);
    va_end(ap);
    if (rc != 0) return -1;
    int ret = execvp(file, argv);
    int saved = errno;
    free(argv);
    errno = saved;
    return ret;
}

__attribute__((visibility("default")))
int execle(const char *pathname, const char *arg, ...) {
    char **argv = NULL;
    char **envp = NULL;
    va_list ap;
    va_start(ap, arg);
    int rc = build_va_argv(arg, ap, &argv, &envp, 1);
    va_end(ap);
    if (rc != 0) return -1;
    int ret = execve(pathname, argv, envp ? envp : environ);
    int saved = errno;
    free(argv);
    errno = saved;
    return ret;
}

__attribute__((visibility("default")))
int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp,
                char *const argv[], char *const envp[]) {
    (void)file_actions;
    (void)attrp;
    pid_t child = fork();
    if (child < 0) return errno;
    if (child == 0) {
        execve(path, argv, envp ? envp : environ);
        _exit(127);
    }
    if (pid) *pid = child;
    return 0;
}

__attribute__((visibility("default")))
int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp,
                 char *const argv[], char *const envp[]) {
    (void)file_actions;
    (void)attrp;
    pid_t child = fork();
    if (child < 0) return errno;
    if (child == 0) {
        execvpe(file, argv, envp ? envp : environ);
        _exit(127);
    }
    if (pid) *pid = child;
    return 0;
}

struct shim_popen_entry {
    FILE *fp;
    pid_t pid;
    struct shim_popen_entry *next;
};
static struct shim_popen_entry *g_popen_list = NULL;

__attribute__((visibility("default")))
int system(const char *command) {
    if (!command) return 1;
    struct sigaction ign, old_int, old_quit;
    memset(&ign, 0, sizeof(ign));
    ign.sa_handler = SIG_IGN;
    sigaction(SIGINT, &ign, &old_int);
    sigaction(SIGQUIT, &ign, &old_quit);

    pid_t pid = fork();
    if (pid < 0) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGQUIT, &old_quit, NULL);
        return -1;
    }
    if (pid == 0) {
        sigaction(SIGINT, &old_int, NULL);
        sigaction(SIGQUIT, &old_quit, NULL);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGQUIT, &old_quit, NULL);
    return status;
}

__attribute__((visibility("default")))
FILE *popen(const char *command, const char *type) {
    int reading = (type && type[0] == 'r');
    int pipefd[2];
    if (pipe(pipefd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    if (pid == 0) {
        if (reading) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
        } else {
            close(pipefd[1]);
            dup2(pipefd[0], STDIN_FILENO);
        }
        close(pipefd[0]);
        close(pipefd[1]);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    int keep = reading ? pipefd[0] : pipefd[1];
    close(reading ? pipefd[1] : pipefd[0]);
    FILE *fp = fdopen(keep, (type && type[0]) ? type : "r");
    if (!fp) {
        close(keep);
        return NULL;
    }
    struct shim_popen_entry *entry =
        (struct shim_popen_entry *)malloc(sizeof(struct shim_popen_entry));
    if (!entry) {
        fclose(fp);
        return NULL;
    }
    entry->fp = fp;
    entry->pid = pid;
    entry->next = g_popen_list;
    g_popen_list = entry;
    return fp;
}

__attribute__((visibility("default")))
int pclose(FILE *fp) {
    struct shim_popen_entry *prev = NULL;
    struct shim_popen_entry *cur = g_popen_list;
    pid_t pid = -1;
    while (cur) {
        if (cur->fp == fp) {
            pid = cur->pid;
            if (prev) prev->next = cur->next;
            else g_popen_list = cur->next;
            free(cur);
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    fclose(fp);
    if (pid < 0) {
        errno = ECHILD;
        return -1;
    }
    int status = -1;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}
#endif
