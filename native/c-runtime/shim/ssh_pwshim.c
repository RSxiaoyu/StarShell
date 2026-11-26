/*
 * ssh_pwshim.c — Synthetic passwd + getpass + seteuid/setegid shim for Dropbear
 * in HarmonyOS sandbox (adapted from BetterSH ssh/pwshim.c & sandbox_compat.c).
 */
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static const char *ss_user_name(void) {
    const char *u = getenv("USER");
    return (u && *u) ? u : "user";
}

static const char *ss_home_dir(void) {
    const char *h = getenv("HOME");
    return (h && *h) ? h : "/data/storage/el2/base/haps/entry/files/home";
}

static struct passwd *ss_fill_passwd(struct passwd *pw) {
    pw->pw_name = (char *)ss_user_name();
    pw->pw_passwd = (char *)"x";
    pw->pw_uid = getuid();
    pw->pw_gid = getgid();
    pw->pw_gecos = (char *)"";
    pw->pw_dir = (char *)ss_home_dir();
    pw->pw_shell = (char *)"sh";
    return pw;
}

__attribute__((visibility("default")))
struct passwd *getpwuid(uid_t uid) {
    static struct passwd pw;
    if (uid != getuid()) return NULL;
    return ss_fill_passwd(&pw);
}

__attribute__((visibility("default")))
struct passwd *getpwnam(const char *name) {
    static struct passwd pw;
    if (!name || strcmp(name, ss_user_name()) != 0) return NULL;
    return ss_fill_passwd(&pw);
}

__attribute__((visibility("default")))
int seteuid(uid_t uid) { return (uid == geteuid()) ? 0 : -1; }

__attribute__((visibility("default")))
int setegid(gid_t gid) { return (gid == getegid()) ? 0 : -1; }

__attribute__((visibility("default")))
int setresuid(uid_t r, uid_t e, uid_t s) { (void)r; (void)s; return (e == geteuid()) ? 0 : -1; }

__attribute__((visibility("default")))
int setresgid(gid_t r, gid_t e, gid_t s) { (void)r; (void)s; return (e == getegid()) ? 0 : -1; }
