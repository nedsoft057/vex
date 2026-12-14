/*
 * libvex: probes for programs under test, plus helpers the runner shares.
 *
 * With no $VEX_SHM in the environment every public call returns at once, so
 * the probes can ship in production builds.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <devctl.h>
#include <atomic.h>

#include "vex_internal.h"

static vex_shared_t *S;          /* NULL when not under the runner */
static enum vex_role ROLE;
static uint32_t GEN;

vex_shared_t *vex_shm_open(const char *name, int create)
{
    int fd = shm_open(name, create ? (O_RDWR | O_CREAT | O_EXCL) : O_RDWR, 0600);
    if (fd == -1) {
        return NULL;
    }
    if (create && ftruncate(fd, sizeof(vex_shared_t)) == -1) {
        close(fd);
        shm_unlink(name);
        return NULL;
    }
    vex_shared_t *s = mmap(NULL, sizeof(vex_shared_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) {
        return NULL;
    }
    if (create) {
        memset(s, 0, sizeof(*s));
        s->magic = VEX_MAGIC;
        s->version = 2;
        s->cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    } else if (s->magic != VEX_MAGIC) {
        munmap(s, sizeof(*s));
        return NULL;
    }
    return s;
}

void vex_log(vex_shared_t *s, int kind, uint32_t req, int32_t a, int32_t b)
{
    unsigned idx = atomic_add_value(&s->nevents, 1);
    if (idx >= VEX_MAX_EVENTS) {
        return;
    }
    vex_event_t *e = &s->events[idx];
    e->cycles = ClockCycles();
    e->req = req;
    e->a = a;
    e->b = b;
    e->kind = (uint32_t)kind;
}

int vex_thread_state(pid_t pid, int tid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/ctl", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        snprintf(path, sizeof(path), "/proc/%d/as", (int)pid);
        fd = open(path, O_RDONLY);
    }
    if (fd == -1) {
        return -1;
    }
    procfs_status st;
    memset(&st, 0, sizeof(st));
    st.tid = tid;
    int rc = devctl(fd, DCMD_PROC_TIDSTATUS, &st, sizeof(st), NULL);
    close(fd);
    return rc == EOK ? st.state : -1;
}

const char *vex_state_name(int st)
{
    switch (st) {
    case STATE_READY:     return "READY";
    case STATE_RUNNING:   return "RUNNING";
    case STATE_SEND:      return "SEND-blocked";
    case STATE_REPLY:     return "REPLY-blocked";
    case STATE_RECEIVE:   return "RECEIVE-blocked";
    case STATE_NANOSLEEP: return "NANOSLEEP";
    case STATE_CONDVAR:   return "CONDVAR";
    case STATE_MUTEX:     return "MUTEX";
    case -1:              return "unknown";
    default:              return "other";
    }
}

const char *vex_point_name(int pt)
{
    switch (pt) {
    case VEX_PRE_RECEIVE: return "pre_receive";
    case VEX_PRE_EFFECT:  return "pre_effect";
    case VEX_POST_EFFECT: return "post_effect";
    default:              return "none";
    }
}

/* ------------------------------------------------------------ public API */

int vex_init(enum vex_role role)
{
    const char *name = getenv("VEX_SHM");
    ROLE = role;
    if (name == NULL || *name == '\0') {
        return 0;
    }
    S = vex_shm_open(name, 0);
    if (S == NULL) {
        fprintf(stderr, "vex: cannot open %s, probes disabled\n", name);
        return 0;
    }
    if (role == VEX_ROLE_SERVER) {
        GEN = S->generation;
        S->server_pid = getpid();
    } else {
        S->client_pid = getpid();
        S->client_tid = (int32_t)pthread_self();
    }
    return 1;
}

void vex_ready(void)
{
    if (S == NULL || ROLE != VEX_ROLE_SERVER) {
        return;
    }
    vex_log(S, EV_SERVER_READY, 0, (int32_t)GEN, getpid());
    S->ready_gen = GEN;
}

uint32_t vex_generation(void)
{
    return S ? GEN : 0;
}

void vex_effect(uint32_t req, int32_t value)
{
    if (S == NULL) {
        return;
    }
    if (req >= VEX_MAX_REQ) {
        atomic_add(&S->overflow, 1);
        return;
    }
    atomic_add(&S->effects[req], 1);
    atomic_add((volatile unsigned *)&S->effect_sum, (unsigned)value);
    vex_log(S, EV_EFFECT, req, (int32_t)GEN, value);
}

void vex_request(uint32_t req)
{
    if (S == NULL) {
        return;
    }
    S->client_tid = (int32_t)pthread_self();
    if (req >= VEX_MAX_REQ) {
        atomic_add(&S->overflow, 1);
        return;
    }
    if (!S->requested[req]) {
        S->requested[req] = 1;
        if (req > S->max_req) {
            S->max_req = req;
        }
    }
    vex_log(S, EV_REQUEST, req, 0, 0);
}

void vex_done(uint32_t req, int ok)
{
    if (S == NULL) {
        return;
    }
    if (req < VEX_MAX_REQ && ok) {
        S->done_ok[req] = 1;
    }
    vex_log(S, ok ? EV_DONE : EV_DONE_FAIL, req, 0, 0);
}

void vex_point(enum vex_point_id pt, uint32_t req)
{
    if (S == NULL || ROLE != VEX_ROLE_SERVER || pt < 1 || pt >= VEX_PT_COUNT) {
        return;
    }
    unsigned hit = atomic_add_value(&S->hits[pt], 1) + 1;
    if (pt == VEX_PRE_EFFECT) {
        vex_log(S, EV_RECEIVED, req, (int32_t)pt, (int32_t)GEN);
    }
    if (S->fired || S->arm_point != (int32_t)pt || hit != S->arm_hit) {
        return;
    }
    S->fired = 1;

    if (S->client_pid > 0) {
        if (pt == VEX_PRE_RECEIVE) {
            /* A means "the client has sent and we have not received": wait,
             * up to 300 ms, until the kernel reports the client SEND-blocked. */
            for (int i = 0; i < 3000; i++) {
                if (vex_thread_state(S->client_pid, S->client_tid) == STATE_SEND) {
                    break;
                }
                struct timespec ts = { 0, 100000 };
                nanosleep(&ts, NULL);
            }
        }
        vex_log(S, EV_CLIENT_STATE, req, vex_thread_state(S->client_pid, S->client_tid), (int32_t)pt);
    }
    vex_log(S, EV_KILLED, req, (int32_t)pt, (int32_t)hit);

    /* Die here, mid-transaction. SIGKILL cannot be caught or cleaned up
     * after, which is exactly what a crash looks like to the client. */
    kill(getpid(), SIGKILL);
    for (;;) {
        pause();
    }
}
