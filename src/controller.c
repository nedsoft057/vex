/*
 * controller: a brake controller, the client side of the system under test.
 *
 * Sends N brake requests to the actuator. Every request carries a req_id
 * that stays the same when it is retried. When MsgSend() fails because the
 * actuator died, the controller drops the dead connection, waits for the
 * supervisor's replacement to register, opens a new connection and sends
 * the same request again: the textbook "retry on failure" that Vex audits.
 *
 *   -n count      requests to send (default 20)
 *   -p pressure   brake pressure per request (default 5)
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

static int open_service(vex_state_t *s, uint32_t id)
{
    for (int tries = 0; tries < 5000; tries++) {
        int coid = name_open(VEX_SERVICE_NAME, 0);
        if (coid != -1) {
            if (id != 0) {
                vex_event(s, EV_RECONNECTED, id, tries, 0);
            }
            return coid;
        }
        struct timespec ts = { 0, 1000000 }; /* 1 ms */
        nanosleep(&ts, NULL);
    }
    return -1;
}

int main(int argc, char **argv)
{
    int count = 20;
    int pressure = 5;
    int opt;
    while ((opt = getopt(argc, argv, "n:p:")) != -1) {
        switch (opt) {
        case 'n': count = atoi(optarg); break;
        case 'p': pressure = atoi(optarg); break;
        default: break;
        }
    }

    vex_state_t *s = vex_attach(0);
    if (s == NULL) {
        return 1;
    }
    s->client_pid = getpid();

    int coid = open_service(s, 0);
    if (coid == -1) {
        fprintf(stderr, "controller: actuator never came up\n");
        return 1;
    }

    int failures = 0;
    for (uint32_t id = 1; id <= (uint32_t)count; id++) {
        vex_brake_msg_t msg = { VEX_MSG_BRAKE, 0, id, pressure };
        vex_brake_reply_t rep;
        int attempt = 0;

        for (;;) {
            vex_event(s, attempt ? EV_RETRY : EV_SEND, id, attempt, 0);
            long r = MsgSend(coid, &msg, sizeof(msg), &rep, sizeof(rep));
            if (r != -1) {
                vex_event(s, EV_DONE, id, rep.status, (int32_t)rep.generation);
                break;
            }

            /* The actuator died somewhere between our send and its reply. */
            int err = errno;
            vex_event(s, EV_SEND_FAILED, id, err, attempt);
            failures++;

            ConnectDetach(coid);
            coid = open_service(s, id);
            if (coid == -1) {
                fprintf(stderr, "controller: lost the actuator for good\n");
                return 2;
            }
            if (++attempt > 5) {
                fprintf(stderr, "controller: giving up on request %u\n", id);
                return 3;
            }
        }
    }

    ConnectDetach(coid);
    return failures ? 10 : 0;
}
