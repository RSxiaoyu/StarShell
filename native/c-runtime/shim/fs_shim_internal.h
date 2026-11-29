#ifndef STARSHELL_FS_SHIM_INTERNAL_H
#define STARSHELL_FS_SHIM_INTERNAL_H

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SYM_SUFFIX ".starshell_sym"
#define SYM_MAGIC  "STARSHELL_SYM:"

const char *starshell_guest_root(void);
void starshell_normalize_path(char *path);
void starshell_ensure_parent_dirs(const char *host_path);
int starshell_copy_file_host(const char *src, const char *dst);

const char *starshell_guest_to_host_raw(const char *path, char *buf, size_t cap);
const char *starshell_remap_sys_path(const char *path, char *buf, size_t cap);
void starshell_strip_guest_root(char *path);
int starshell_host_path_for_dirfd(int dirfd, const char *path, char *out, size_t cap);

int starshell_make_sidecar_path(const char *linkpath, char *out, size_t cap);
int starshell_read_sidecar_host(const char *host_path, char *target, size_t cap);
int starshell_write_sidecar_host(const char *target, const char *host_link);
int starshell_sidecar_exists_at(int dirfd, const char *pathname, char *target_out, size_t cap);

#ifdef STARSHELL_GLIBC_EXEC
struct starshell_gate_hooks {
    long (*execve_hook)(const char *path, char *const argv[], char *const envp[]);
    long (*tty_open_hook)(const char *guest_path, int flags, mode_t mode, int *handled);
    long (*ioctl_hook)(int fd, unsigned long req, void *arg, int *handled);
    void (*close_hook)(int fd);
};

void starshell_rt_env_snapshot(void);
char **starshell_env_merge(char *const envp[]);
long starshell_execve_gate(const char *pathname, char *const argv[], char *const envp[]);

void starshell_mark_tty_fd(int fd, int on);
int starshell_open_dev_tty_fd(void);
long starshell_tty_open_hook(const char *guest_path, int flags, mode_t mode, int *handled);
long starshell_tty_ioctl_hook(int fd, unsigned long req, void *arg, int *handled);
void starshell_tty_close_hook(int fd);

const char *starshell_self_exe(void);
#endif

#endif /* STARSHELL_FS_SHIM_INTERNAL_H */
