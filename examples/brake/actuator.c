/*
 * examples/brake/actuator.c: a brake actuator server (native message passing).
 *
 * Clients name_open("vex_brake") and MsgSend() brake requests. Each request
 * moves the brake. Built with the Vex probes; without the vex runner they
 * do nothing.
 *
 *   actuator        naive: a retried request moves the brake again
 *   actuator -d     keeps a crash-safe journal of request ids in shared
 *                   memory and answers a retried request from the journal
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>

#include "vex.h"
#include "brake.h"

typedef struct {
    uint8_t seen[BRAKE_MAX_REQ];
    int32_t answer[BRAKE_MAX_REQ];
    int32_t pressure;
} journal_t;

static journal_t *open_journal(int fresh)
{
    int fd = shm_open(BRAKE_JOURNAL, O_RDWR | O_CREAT, 0600);
    if (fd == -1 || ftruncate(fd, sizeof(journal_t)) == -1) {
        perror("actuator: journal");
        exit(1);
    }
    journal_t *j = mmap(NULL, sizeof(journal_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (j == MAP_FAILED) {
        perror("actuator: mmap");
        exit(1);
    }
    if (fresh) {
        memset(j, 0, sizeof(*j));
    }
    return j;
}

typedef union {
    uint16_t         type;
    struct _pulse    pulse;
    brake_msg_t      brake;
} rx_t;

int main(int argc, char **argv)
{
    int journal_on = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d")) journal_on = 1;
    }
    vex_init(VEX_ROLE_SERVER);

    /* Under test, every Vex run starts from an empty journal (generation 1);
     * restarts within the run keep it, which is the point. */
    journal_t *j = journal_on ? open_journal(vex_generation() <= 1) : NULL;
    int32_t pressure = j ? j->pressure : 0;

    name_attach_t *att = name_attach(NULL, BRAKE_SERVICE, 0);
    if (att == NULL) {
        perror("actuator: name_attach");
        return 1;
    }
    vex_ready();

    for (;;) {
        rx_t msg;
        rcvid_t rcvid = MsgReceive(att->chid, &msg, sizeof(msg), NULL);
        if (rcvid == -1) {
            if (errno == EINTR) continue;
            perror("actuator: MsgReceive");
            return 1;
        }
        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) ConnectDetach(msg.pulse.scoid);
            continue;
        }
        if (msg.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (msg.type != BRAKE_MSG_APPLY) { MsgError(rcvid, ENOSYS); continue; }

        uint32_t id = msg.brake.req_id;
        if (id == 0 || id >= BRAKE_MAX_REQ) { MsgError(rcvid, EINVAL); continue; }

        vex_point(VEX_PRE_EFFECT, id);                 /* B */

        brake_reply_t rep = { .req_id = id };
        if (j && j->seen[id]) {
            rep.status = BRAKE_DUPLICATE;              /* already done before a crash */
            rep.total = j->answer[id];
        } else {
            pressure += msg.brake.pressure;            /* the side effect */
            vex_effect(id, msg.brake.pressure);
            if (j) {
                j->pressure = pressure;
                j->answer[id] = pressure;
                j->seen[id] = 1;
            }
            rep.status = BRAKE_APPLIED;
            rep.total = pressure;
        }

        vex_point(VEX_POST_EFFECT, id);                /* C */
        MsgReply(rcvid, EOK, &rep, sizeof(rep));
        vex_point(VEX_PRE_RECEIVE, id + 1);            /* A, for the next request */
    }
}
