#include <stdio.h>
#include <unistd.h>

__attribute__((visibility("default")))
int starshell_applet_main(int argc, char **argv) {
    printf("pid=%d ppid=%d argc=%d arg1=%s",
           (int)getpid(),
           (int)getppid(),
           argc,
           (argc > 1 && argv[1]) ? argv[1] : "");
    fflush(stdout);
    return 0;
}
