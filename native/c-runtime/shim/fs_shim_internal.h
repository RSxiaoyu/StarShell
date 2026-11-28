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
void starshell_rt_env_snapshot(void);
char **starshell_env_merge(const char *const envp[]);
void starshell_mark_tty_fd(int fd, int on);
int starshell_open_dev_tty_fd(void);
int starshell_fake_root(void);
const char *starshell_self_exe(void);
#endif

#endif /* STARSHELL_FS_SHIM_INTERNAL_H */
