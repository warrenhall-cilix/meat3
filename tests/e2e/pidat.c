// pidat <pid> <program> [args...]: start <program> as a child with exactly that pid (clone3 set_tid), print the pid, and
// exit without waiting. tests/e2e/baconator_e2e.py uses it to make a pid be reused on purpose. Needs CAP_SYS_ADMIN in the
// pid namespace (docker run --cap-add SYS_ADMIN); prints why and exits 1 when the kernel refuses.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: pidat <pid> <program> [args...]\n");
        return 2;
    }
    pid_t tid[1] = {(pid_t)atoi(argv[1])};
    struct clone_args a;
    memset(&a, 0, sizeof a);
    a.exit_signal = SIGCHLD;
    a.set_tid = (uintptr_t)tid;
    a.set_tid_size = 1;
    long r = syscall(SYS_clone3, &a, sizeof a);
    if (r < 0) {
        fprintf(stderr, "pidat: clone3 with set_tid=%d: %s\n", tid[0], strerror(errno));
        return 1;
    }
    if (r == 0) {
        execvp(argv[2], argv + 2);
        _exit(127);
    }
    printf("%ld\n", r);
    return 0;
}
