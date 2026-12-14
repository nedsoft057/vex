/*
 * examples/brake/controller.c: a brake controller (the client).
 *
 * Sends N brake requests. On failure (the actuator died) it drops the dead
 * connection, waits for the replacement to register, reconnects and sends the
 * same request id again: the standard "retry on failure".
 *
 *   controller [-n count] [-p pressure]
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

static int connect_actuator(void)
{
    for (int tries = 0; tries < 5000; tries++) {          /* up to ~5 s */
        int coid = name_open(BRAKE_SERVICE, 0);
        if (coid != -1) return coid;
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return -1;
}

int main(int argc, char **argv)
{
    int count = 10, pressure = 5, opt;
    while ((opt = getopt(argc, argv, "n:p:")) != -1) {
        if (opt == 'n') count = atoi(optarg);
        if (opt == 'p') pressure = atoi(optarg);
    }
    if (count <= 0 || count >= BRAKE_MAX_REQ) {
        fprintf(stderr, "controller: -n must be 1..%d\n", BRAKE_MAX_REQ - 1);
        return 2;
    }
    vex_init(VEX_ROLE_CLIENT);

    int coid = connect_actuator();
    if (coid == -1) { fprintf(stderr, "controller: actuator not found\n"); return 1; }

    for (uint32_t id = 1; id <= (uint32_t)count; id++) {
        brake_msg_t msg = { BRAKE_MSG_APPLY, 0, id, pressure };
        brake_reply_t rep;
        vex_request(id);
        for (int attempt = 0;; attempt++) {
            if (MsgSend(coid, &msg, sizeof(msg), &rep, sizeof(rep)) != -1) break;
            if (attempt >= 5) {
                fprintf(stderr, "controller: request %u failed: %s\n", id, strerror(errno));
                vex_done(id, 0);
                return 1;
            }
            ConnectDetach(coid);                           /* the actuator is gone */
            coid = connect_actuator();
            if (coid == -1) { fprintf(stderr, "controller: actuator did not come back\n"); vex_done(id, 0); return 1; }
        }
        vex_done(id, 1);
    }
    ConnectDetach(coid);
    return 0;
}
