/*
 * supervisor: keeps the actuator alive.
 *
 * Starts the actuator with posix_spawn(), waits for it with waitpid(), and
 * starts a new generation whenever it dies. This is the part every resilient
 * QNX design already has. Vex's point is what happens next: the restart
 * works, the client retries, and the question is whether the brake moved
 * once or twice.
 *
 *   supervisor [-d] /path/to/actuator
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "vex.h"

extern char **environ;

static volatile sig_atomic_t stopping = 0;
static pid_t child = -1;

static void on_term(int sig)
{
    (void)sig;
    stopping = 1;
    if (child > 0) {
        kill(child, SIGTERM);
    }
}

int main(int argc, char **argv)
{
    int dedup = 0;
    int opt;
    while ((opt = getopt(argc, argv, "d")) != -1) {
        if (opt == 'd') {
            dedup = 1;
        }
    }
    if (optind >= argc) {
        fprintf(stderr, "usage: supervisor [-d] /path/to/actuator\n");
        return 1;
    }
    const char *path = argv[optind];

    vex_state_t *s = vex_attach(0);
    if (s == NULL) {
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    int restarts = 0;
    while (!stopping && restarts <= 10) {
        char *cargv[] = { (char *)path, dedup ? "-d" : NULL, NULL };
        s->generation++;
        if (posix_spawn(&child, path, NULL, NULL, cargv, environ) != 0) {
            perror("supervisor: posix_spawn");
            return 1;
        }
        vex_event(s, EV_SPAWNED, 0, (int32_t)s->generation, (int32_t)child);

        int status = 0;
        pid_t r;
        do {
            r = waitpid(child, &status, 0);
        } while (r == -1 && errno == EINTR && !stopping);

        if (stopping) {
            break;
        }
        int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        vex_event(s, EV_CHILD_DIED, 0, (int32_t)s->generation, sig);
        fprintf(stderr, "supervisor: actuator gen %u died (signal %d), restarting\n",
                s->generation, sig);
        restarts++;
    }

    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    return 0;
}
