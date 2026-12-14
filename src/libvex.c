/*
 * libvex: the probe library.
 *
 * A probe is a named point in a server's message loop. When the runner arms
 * a point, the Nth time the server reaches it the probe kills the process
 * with SIGKILL from inside, so the fault lands on an exact IPC state instead
 * of a wall-clock guess. All bookkeeping lives in POSIX shared memory, which
 * the QNX process manager keeps alive when the actuator dies.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <atomic.h>
#include <devctl.h>
#include <sys/procfs.h>
#include <sys/states.h>

#include "vex.h"

vex_state_t *vex_attach(int create)
{
    int fd = shm_open(VEX_SHM_NAME, create ? (O_RDWR | O_CREAT) : O_RDWR, 0666);
    if (fd == -1) {
        perror("vex: shm_open");
        return NULL;
    }
    if (create && ftruncate(fd, sizeof(vex_state_t)) == -1) {
        perror("vex: ftruncate");
        close(fd);
        return NULL;
    }
    vex_state_t *s = mmap(NULL, sizeof(vex_state_t), PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) {
        perror("vex: mmap");
        return NULL;
    }
    if (create && s->magic != VEX_MAGIC) {
        vex_reset(s);
    }
    return s;
}

void vex_reset(vex_state_t *s)
{
    memset(s, 0, sizeof(*s));
    s->magic = VEX_MAGIC;
    s->version = 1;
    s->cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
}

void vex_event(vex_state_t *s, int kind, uint32_t req_id, int32_t a, int32_t b)
{
    /* atomic_add_value returns the old value: a lock-free slot reservation
     * that is safe across processes sharing this mapping. */
    unsigned idx = atomic_add_value(&s->nevents, 1);
    if (idx >= VEX_MAX_EVENTS) {
        return;
    }
    vex_event_t *e = &s->events[idx];
    e->cycles = ClockCycles();
    e->kind = (uint32_t)kind;
    e->req_id = req_id;
    e->a = a;
    e->b = b;
}

/* Read the kernel's view of a thread's state through procfs. This is the
 * evidence that the fault landed where we said: at point B or C the client
 * must be REPLY-blocked on us. Returns -1 if it cannot be read. */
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
    if (rc != EOK) {
        return -1;
    }
    return st.state;
}

const char *vex_state_name(int st)
{
    switch (st) {
    case STATE_READY:   return "READY";
    case STATE_RUNNING: return "RUNNING";
    case STATE_SEND:    return "SEND-blocked";
    case STATE_REPLY:   return "REPLY-blocked";
    case STATE_RECEIVE: return "RECEIVE-blocked";
    case STATE_NANOSLEEP: return "NANOSLEEP";
    case -1:            return "unknown";
    default:            return "other";
    }
}

void vex_probe(vex_state_t *s, vex_point_t pt, uint32_t req_id)
{
    unsigned hit = atomic_add_value(&s->hits[pt], 1) + 1;

    if (s->fired || s->arm_point != (int32_t)pt || hit != s->arm_hit) {
        return;
    }
    s->fired = 1;
    if (pt == VEX_PT_PRE_RECEIVE && s->client_pid > 0) {
        /* Point A means "the client has sent and we have not received".
         * Wait (up to 200 ms) until the kernel reports the client
         * SEND-blocked on us, so the crash lands in exactly that state. */
        for (int i = 0; i < 2000; i++) {
            if (vex_thread_state(s->client_pid, 1) == STATE_SEND) {
                break;
            }
            struct timespec ts = { 0, 100000 };
            nanosleep(&ts, NULL);
        }
    }
    if (s->client_pid > 0) {
        vex_event(s, EV_CLIENT_STATE, req_id, vex_thread_state(s->client_pid, 1), (int32_t)pt);
    }
    vex_event(s, EV_KILLED, req_id, (int32_t)pt, (int32_t)hit);

    /* Die here, mid-transaction. SIGKILL cannot be caught, so the server gets
     * no chance to tidy up: exactly what a crash looks like to its clients. */
    kill(getpid(), SIGKILL);
    for (;;) {
        pause();
    }
}

double vex_us(const vex_state_t *s, uint64_t cycles)
{
    if (s->cycles_per_sec == 0) {
        return 0.0;
    }
    return (double)cycles * 1e6 / (double)s->cycles_per_sec;
}
