/*
 * examples/pump/pumpd.c: an infusion pump driver written as a QNX resource
 * manager. Clients open /dev/vexpump and send DCMD_PUMP_DOSE with devctl().
 * Each dose drives the (simulated) pump motor: the side effect.
 *
 *   pumpd        naive: a retried dose is delivered again
 *   pumpd -d     journals dose ids in crash-safe shared memory
 *
 * Only probes B and C are placed: the resource-manager framework does the
 * receive for us, so there is no natural spot for A. Vex adapts.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/mman.h>

#include "vex.h"
#include "pump.h"

typedef struct {
    uint8_t seen[PUMP_MAX_REQ];
    int32_t answer[PUMP_MAX_REQ];
    int32_t delivered;
} journal_t;

static journal_t *J;
static int32_t delivered;

static journal_t *open_journal(int fresh)
{
    int fd = shm_open(PUMP_JOURNAL, O_RDWR | O_CREAT, 0600);
    if (fd == -1 || ftruncate(fd, sizeof(journal_t)) == -1) { perror("pumpd: journal"); exit(1); }
    journal_t *j = mmap(NULL, sizeof(journal_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (j == MAP_FAILED) { perror("pumpd: mmap"); exit(1); }
    if (fresh) memset(j, 0, sizeof(*j));
    return j;
}

static void run_motor(int32_t ul)
{
    delivered += ul;           /* stand-in for driving the pump hardware */
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) return status;
    if (msg->i.dcmd != DCMD_PUMP_DOSE) return ENOSYS;
    if (msg->i.nbytes < sizeof(pump_dose_t)) return EINVAL;

    pump_dose_t *d = _DEVCTL_DATA(msg->i);
    uint32_t id = d->dose_id;
    if (id == 0 || id >= PUMP_MAX_REQ || d->microliters <= 0) return EINVAL;

    vex_point(VEX_PRE_EFFECT, id);                 /* B */

    if (J && J->seen[id]) {
        d->duplicate = 1;
        d->delivered = J->answer[id];
    } else {
        run_motor(d->microliters);                 /* the side effect */
        vex_effect(id, d->microliters);
        if (J) { J->delivered = delivered; J->answer[id] = delivered; J->seen[id] = 1; }
        d->duplicate = 0;
        d->delivered = delivered;
    }

    vex_point(VEX_POST_EFFECT, id);                /* C */

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = 0;
    msg->o.nbytes = sizeof(pump_dose_t);
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + sizeof(pump_dose_t));
}

int main(int argc, char **argv)
{
    int journal_on = (argc > 1 && !strcmp(argv[1], "-d"));
    vex_init(VEX_ROLE_SERVER);
    if (journal_on) { J = open_journal(vex_generation() <= 1); delivered = J->delivered; }

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) { perror("pumpd: dispatch_create"); return 1; }

    static resmgr_connect_funcs_t cf;
    static resmgr_io_funcs_t iof;
    static iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.devctl = io_devctl;
    iofunc_attr_init(&attr, S_IFNAM | 0666, NULL, NULL);

    resmgr_attr_t ra;
    memset(&ra, 0, sizeof(ra));
    ra.nparts_max = 1;
    ra.msg_max_size = 2048;
    if (resmgr_attach(dpp, &ra, PUMP_PATH, _FTYPE_ANY, 0, &cf, &iof, &attr) == -1) {
        perror("pumpd: resmgr_attach");
        return 1;
    }
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    vex_ready();
    for (;;) {
        dispatch_context_t *n = dispatch_block(ctp);
        if (n == NULL) { if (errno == EINTR) continue; perror("pumpd: dispatch_block"); return 1; }
        ctp = n;
        dispatch_handler(ctp);
    }
}
