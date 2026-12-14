/*
 * Shared state between the vex runner and the libvex probes in the programs
 * under test. Lives in a POSIX shared memory object (name in $VEX_SHM) that
 * the QNX process manager keeps alive when a server process is killed.
 */
#ifndef VEX_INTERNAL_H
#define VEX_INTERNAL_H

#include <stdint.h>
#include <sys/types.h>
#include "../include/vex.h"

#define VEX_MAX_REQ     4096
#define VEX_MAX_EVENTS  16384
#define VEX_PT_COUNT    4          /* index 0 unused, 1..3 = A,B,C */
#define VEX_MAGIC       0x56455832u /* "VEX2" */

typedef enum {
    EV_SERVER_START = 1, EV_SERVER_READY, EV_SERVER_DIED,
    EV_REQUEST, EV_RECEIVED, EV_EFFECT, EV_DONE, EV_DONE_FAIL,
    EV_PROBE, EV_KILLED, EV_CLIENT_STATE, EV_CLIENT_EXIT,
} vex_ev_t;

typedef struct {
    uint64_t cycles;
    uint32_t kind;
    uint32_t req;
    int32_t  a, b;
} vex_event_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t cycles_per_sec;

    /* fault plan (written by the runner before the run) */
    int32_t  arm_point;            /* 0 = no fault */
    uint32_t arm_hit;
    uint32_t fired;
    uint32_t hits[VEX_PT_COUNT];   /* how many times each point was reached */

    /* processes */
    pid_t    server_pid;
    uint32_t generation;           /* bumped by the runner on each server start */
    uint32_t ready_gen;            /* set by vex_ready() */
    pid_t    client_pid;
    int32_t  client_tid;

    /* ground truth */
    uint32_t effects[VEX_MAX_REQ];
    int32_t  effect_sum;
    uint8_t  requested[VEX_MAX_REQ];
    uint8_t  done_ok[VEX_MAX_REQ];
    uint32_t max_req;
    uint32_t overflow;             /* request ids that did not fit */

    uint32_t nevents;
    vex_event_t events[VEX_MAX_EVENTS];
} vex_shared_t;

/* libvex internals the runner also uses */
vex_shared_t *vex_shm_open(const char *name, int create);
int           vex_thread_state(pid_t pid, int tid);
const char   *vex_state_name(int st);
const char   *vex_point_name(int pt);
void          vex_log(vex_shared_t *s, int kind, uint32_t req, int32_t a, int32_t b);

#endif
