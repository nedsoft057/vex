/*
 * actuator: a brake actuator server, the system under test.
 *
 * Clients reach it with name_open(VEX_SERVICE_NAME) and send brake requests
 * with MsgSend(). Each request moves the brake (the side effect). The three
 * vex_probe() calls mark the IPC states Vex can crash the server in.
 *
 *   -d   remember request ids across crashes, so a retried request is
 *        answered from the record instead of moving the brake again
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#include "vex.h"

typedef union {
    uint16_t          type;
    struct _pulse     pulse;
    vex_brake_msg_t   brake;
} rx_t;

int main(int argc, char **argv)
{
    int dedup_flag = 0;
    int opt;
    while ((opt = getopt(argc, argv, "d")) != -1) {
        if (opt == 'd') {
            dedup_flag = 1;
        }
    }

    vex_state_t *s = vex_attach(0);
    if (s == NULL) {
        return 1;
    }
    if (dedup_flag) {
        s->dedup = 1;
    }
    s->actuator_pid = getpid();
    uint32_t gen = s->generation;

    name_attach_t *att = name_attach(NULL, VEX_SERVICE_NAME, 0);
    if (att == NULL) {
        perror("actuator: name_attach");
        return 1;
    }
    fprintf(stderr, "actuator: gen %u up as pid %d (dedup %s)\n",
            gen, getpid(), s->dedup ? "on" : "off");

    for (;;) {
        rx_t msg;

        rcvid_t rcvid = MsgReceive(att->chid, &msg, sizeof(msg), NULL);
        if (rcvid == -1) {
            perror("actuator: MsgReceive");
            continue;
        }

        if (rcvid == 0) {
            /* Pulses from name_attach's channel: tidy up dead connections. */
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                ConnectDetach(msg.pulse.scoid);
            }
            continue;
        }

        if (msg.type == _IO_CONNECT) {
            /* name_open() sends this first; accept it. */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type != VEX_MSG_BRAKE) {
            MsgError(rcvid, ENOSYS);
            continue;
        }

        uint32_t id = msg.brake.req_id;
        if (id >= VEX_MAX_REQ) {
            MsgError(rcvid, EINVAL);
            continue;
        }
        vex_event(s, EV_RECEIVED, id, (int32_t)gen, 0);

        /* Point B: the client is REPLY-blocked on us; nothing has happened yet. */
        vex_probe(s, VEX_PT_PRE_EFFECT, id);

        vex_brake_reply_t rep;
        memset(&rep, 0, sizeof(rep));
        rep.req_id = id;
        rep.generation = gen;

        if (s->dedup && s->seen[id]) {
            /* Already applied by a previous incarnation: answer from the record. */
            rep.status = 1;
            rep.total = s->last_total[id];
            vex_event(s, EV_SUPPRESSED, id, (int32_t)gen, 0);
        } else {
            /* The side effect. In a real actuator this is the write to the
             * brake controller; here it is the shared ledger Vex audits. */
            s->pressure_total += msg.brake.pressure;
            s->effects[id]++;
            s->seen[id] = 1;
            s->last_total[id] = s->pressure_total;
            rep.status = 0;
            rep.total = s->pressure_total;
            vex_event(s, EV_EFFECT, id, (int32_t)gen, msg.brake.pressure);
        }

        /* Point C: the brake moved, but the client has not heard back. */
        vex_probe(s, VEX_PT_POST_EFFECT, id);

        MsgReply(rcvid, EOK, &rep, sizeof(rep));
        vex_event(s, EV_REPLIED, id, (int32_t)gen, rep.status);

        /* Point A: between requests. Hit N fires after the Nth reply, once
         * the client has sent request N+1 and we have not taken it. */
        vex_probe(s, VEX_PT_PRE_RECEIVE, id + 1);
    }
}
