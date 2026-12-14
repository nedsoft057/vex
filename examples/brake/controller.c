/*
 * examples/brake/controller.c: a brake controller (the client).
 *
 * Sends N brake requests. On failure (the actuator died) it drops the dead
 * connection, waits for the replacement to register, reconnects and sends the
 * same request id again: the standard "retry on failure".
 *
 *   controller [-n count] [-p pressure] [-v]
 *
 * -v logs every request, every failure and reconnect, and the final pressure.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "vex.h"
#include "brake.h"

static int verbose, last_tries;

static int connect_actuator(void)
{
    for (int tries = 0; tries < 5000; tries++) {          /* up to ~5 s */
        int coid = name_open(BRAKE_SERVICE, 0);
        if (coid != -1) { last_tries = tries + 1; return coid; }
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return -1;
}

int main(int argc, char **argv)
{
    int count = 10, pressure = 5, opt;
    while ((opt = getopt(argc, argv, "n:p:v")) != -1) {
        if (opt == 'n') count = atoi(optarg);
        if (opt == 'p') pressure = atoi(optarg);
        if (opt == 'v') verbose = 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (count <= 0 || count >= BRAKE_MAX_REQ) {
        fprintf(stderr, "controller: -n must be 1..%d\n", BRAKE_MAX_REQ - 1);
        return 2;
    }
    vex_init(VEX_ROLE_CLIENT);

    int coid = connect_actuator();
    if (coid == -1) { fprintf(stderr, "controller: actuator not found\n"); return 1; }

    int32_t total = 0;
    for (uint32_t id = 1; id <= (uint32_t)count; id++) {
        brake_msg_t msg = { BRAKE_MSG_APPLY, 0, id, pressure };
        brake_reply_t rep;
        vex_request(id);
        for (int attempt = 0;; attempt++) {
            if (MsgSend(coid, &msg, sizeof(msg), &rep, sizeof(rep)) != -1) {
                total = rep.total;
                if (verbose)
                    printf("controller: request %u  %s  brake pressure now %d\n", id,
                           rep.status == BRAKE_DUPLICATE ? "already done, answered from the record" : "applied",
                           rep.total);
                break;
            }
            if (verbose) printf("controller: request %u  MsgSend failed: %s\n", id, strerror(errno));
            if (attempt >= 5) {
                fprintf(stderr, "controller: request %u failed: %s\n", id, strerror(errno));
                vex_done(id, 0);
                return 1;
            }
            ConnectDetach(coid);                           /* the actuator is gone */
            coid = connect_actuator();
            if (coid == -1) { fprintf(stderr, "controller: actuator did not come back\n"); vex_done(id, 0); return 1; }
            if (verbose) printf("controller: reconnected after %d tries, retrying request %u\n", last_tries, id);
        }
        vex_done(id, 1);
    }
    ConnectDetach(coid);
    if (verbose) printf("controller: total brake pressure %d, expected %d\n", total, count * pressure);
    return 0;
}
