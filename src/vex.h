/*
 * Vex: find the retry that fires your actuator twice.
 *
 * Shared definitions for the Vex demo stack and the libvex probe library.
 * Everything here targets QNX OS 8.0 (native message passing).
 */
#ifndef VEX_H
#define VEX_H

#include <stdint.h>
#include <sys/types.h>

#define VEX_SERVICE_NAME   "vex_brake"      /* name_attach() name of the actuator */
#define VEX_SHM_NAME       "/vex_state"     /* shared memory that outlives a crash */

#define VEX_MAX_REQ        4096             /* request ids tracked per run */
#define VEX_MAX_EVENTS     8192             /* timeline events per run */

/* ---------- wire protocol (client <-> actuator) ---------- */

#define VEX_MSG_BRAKE      0x5601           /* first field never collides with _IO_* (< 0x100) */

typedef struct {
    uint16_t type;          /* VEX_MSG_BRAKE */
    uint16_t pad;
    uint32_t req_id;        /* stable across retries: the idempotency token */
    int32_t  pressure;      /* brake pressure delta, percent */
} vex_brake_msg_t;

typedef struct {
    int32_t  status;        /* 0 = applied, 1 = duplicate suppressed */
    uint32_t req_id;
    int32_t  total;         /* actuator's running pressure after this request */
    uint32_t generation;    /* which incarnation of the actuator answered */
} vex_brake_reply_t;

/* ---------- probe points ---------- */

typedef enum {
    VEX_PT_NONE = 0,
    VEX_PT_PRE_RECEIVE,     /* A: client is SEND-blocked, server has not taken it  */
    VEX_PT_PRE_EFFECT,      /* B: server holds the message, has not acted          */
    VEX_PT_POST_EFFECT,     /* C: server acted, client is still REPLY-blocked       */
    VEX_PT_COUNT
} vex_point_t;

static inline const char *vex_point_name(int p) {
    switch (p) {
    case VEX_PT_PRE_RECEIVE: return "pre_receive";
    case VEX_PT_PRE_EFFECT:  return "pre_effect";
    case VEX_PT_POST_EFFECT: return "post_effect";
    default:                 return "none";
    }
}

/* ---------- timeline events ---------- */

typedef enum {
    EV_SEND = 1,            /* client entered MsgSend          */
    EV_RECEIVED,            /* actuator returned from MsgReceive */
    EV_EFFECT,              /* actuator applied a side effect  */
    EV_SUPPRESSED,          /* actuator recognised a duplicate */
    EV_REPLIED,             /* actuator replied                */
    EV_KILLED,              /* probe fired SIGKILL             */
    EV_SEND_FAILED,         /* client's MsgSend returned -1    */
    EV_RECONNECTED,         /* client re-opened the service    */
    EV_RETRY,               /* client re-sent the same req_id  */
    EV_DONE,                /* client got its reply            */
    EV_SPAWNED,             /* supervisor started an actuator  */
    EV_CHILD_DIED,          /* supervisor saw the actuator die */
    EV_CLIENT_STATE         /* supervisor sampled client thread state at death */
} vex_event_kind_t;

typedef struct {
    uint64_t cycles;        /* ClockCycles() */
    uint32_t kind;
    uint32_t req_id;
    int32_t  a;             /* event specific */
    int32_t  b;
} vex_event_t;

/* ---------- shared state ---------- */

typedef struct {
    uint32_t magic;
    uint32_t version;

    /* fault plan, written by the runner */
    int32_t  arm_point;     /* vex_point_t */
    uint32_t arm_hit;       /* fire on the Nth time the point is reached (1 based) */
    uint32_t hits[VEX_PT_COUNT];
    uint32_t fired;         /* 1 once the fault has been injected */

    /* actuator policy */
    int32_t  dedup;         /* 1 = remember req_ids across crashes */

    /* who is who */
    pid_t    client_pid;
    pid_t    actuator_pid;
    uint32_t generation;

    /* the ground truth: how many times did each request move the brake */
    uint32_t effects[VEX_MAX_REQ];
    uint8_t  seen[VEX_MAX_REQ];         /* dedup table, survives restarts */
    int32_t  last_total[VEX_MAX_REQ];   /* cached reply for duplicates */
    int32_t  pressure_total;

    /* timeline */
    uint32_t nevents;
    vex_event_t events[VEX_MAX_EVENTS];

    uint64_t cycles_per_sec;
} vex_state_t;

#define VEX_MAGIC 0x56455821u /* "VEX!" */

/* libvex */
vex_state_t *vex_attach(int create);
void         vex_reset(vex_state_t *s);
void         vex_event(vex_state_t *s, int kind, uint32_t req_id, int32_t a, int32_t b);
void         vex_probe(vex_state_t *s, vex_point_t pt, uint32_t req_id);
double       vex_us(const vex_state_t *s, uint64_t cycles);
int          vex_thread_state(pid_t pid, int tid);
const char  *vex_state_name(int st);

#endif
