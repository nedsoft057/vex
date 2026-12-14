/*
 * vex: the runner.
 *
 *   vex run    [-P point] [-a hit] [-d] [-n count] [-B bindir] [-q]
 *   vex matrix [-n count] [-B bindir] [-j out.json]
 *
 * One run: reset the shared state, arm a single fault (crash the actuator the
 * a-th time it reaches point P), start the supervisor and the controller,
 * then audit the ledger. A request that moved the brake more than once is a
 * duplicate side effect: the bug Vex exists to find.
 *
 * The matrix runs every point at every message index, with and without the
 * actuator's dedup record, and prints the verdict table.
 */
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/wait.h>

#include "vex.h"

extern char **environ;

#define C_RST  "\033[0m"
#define C_DIM  "\033[2m"
#define C_BOLD "\033[1m"
#define C_RED  "\033[31m"
#define C_GRN  "\033[32m"
#define C_YEL  "\033[33m"
#define C_CYN  "\033[36m"

static int quiet = 0;

typedef struct {
    int    point;
    int    hit;
    int    dedup;
    int    count;
    int    fired;
    int    duplicates;      /* requests applied more than once */
    int    lost;            /* requests never applied */
    int    client_state;    /* client thread state when the fault fired */
    double recovery_us;     /* fault -> client's reply for that request */
    int    exit_code;
} result_t;

static int parse_point(const char *name)
{
    for (int p = 1; p < VEX_PT_COUNT; p++) {
        if (strcmp(name, vex_point_name(p)) == 0) {
            return p;
        }
    }
    if (strcmp(name, "A") == 0) return VEX_PT_PRE_RECEIVE;
    if (strcmp(name, "B") == 0) return VEX_PT_PRE_EFFECT;
    if (strcmp(name, "C") == 0) return VEX_PT_POST_EFFECT;
    return VEX_PT_NONE;
}

static pid_t start_prog(const char *bindir, const char *prog, char *const extra[])
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", bindir, prog);
    char *argv[8] = { path };
    int i = 1;
    for (int k = 0; extra && extra[k] && i < 7; k++) {
        argv[i++] = extra[k];
    }
    argv[i] = NULL;
    pid_t pid = -1;
    if (posix_spawn(&pid, path, NULL, NULL, argv, environ) != 0) {
        perror(path);
        return -1;
    }
    return pid;
}

static int wait_for_service(void)
{
    for (int i = 0; i < 3000; i++) {
        int coid = name_open(VEX_SERVICE_NAME, 0);
        if (coid != -1) {
            name_close(coid);
            return 0;
        }
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return -1;
}

static const char *kind_name(int k)
{
    switch (k) {
    case EV_SEND:         return "send";
    case EV_RECEIVED:     return "received";
    case EV_EFFECT:       return "BRAKE APPLIED";
    case EV_SUPPRESSED:   return "duplicate suppressed";
    case EV_REPLIED:      return "replied";
    case EV_KILLED:       return "VEX: SIGKILL";
    case EV_SEND_FAILED:  return "MsgSend failed";
    case EV_RECONNECTED:  return "reconnected";
    case EV_RETRY:        return "retry";
    case EV_DONE:         return "reply received";
    case EV_SPAWNED:      return "actuator started";
    case EV_CHILD_DIED:   return "actuator died";
    case EV_CLIENT_STATE: return "client state";
    default:              return "?";
    }
}

static void print_timeline(vex_state_t *s, uint32_t around)
{
    static uint32_t running[VEX_MAX_REQ];
    memset(running, 0, sizeof(running));
    uint64_t t0 = s->nevents ? s->events[0].cycles : 0;
    unsigned n = s->nevents < VEX_MAX_EVENTS ? s->nevents : VEX_MAX_EVENTS;
    printf(C_DIM "  %10s  %-5s  %-22s  %s" C_RST "\n", "t (us)", "req", "event", "detail");
    for (unsigned i = 0; i < n; i++) {
        vex_event_t *e = &s->events[i];
        if (e->kind == EV_EFFECT && e->req_id < VEX_MAX_REQ) {
            running[e->req_id]++;
        }
        if (around && e->req_id && (e->req_id + 1 < around || e->req_id > around + 1)) {
            continue;
        }
        const char *col = "";
        char detail[96] = "";
        switch (e->kind) {
        case EV_EFFECT:
            col = running[e->req_id] > 1 ? C_RED C_BOLD : C_GRN;
            snprintf(detail, sizeof(detail), "gen %d, pressure +%d%s",
                     e->a, e->b, running[e->req_id] > 1 ? "   <-- SECOND TIME" : "");
            break;
        case EV_SUPPRESSED:
            col = C_GRN;
            snprintf(detail, sizeof(detail), "gen %d answered from the record", e->a);
            break;
        case EV_KILLED:
            col = C_YEL C_BOLD;
            snprintf(detail, sizeof(detail), "at %s, hit %d", vex_point_name(e->a), e->b);
            break;
        case EV_CLIENT_STATE:
            col = C_CYN;
            snprintf(detail, sizeof(detail), "controller is %s", vex_state_name(e->a));
            break;
        case EV_SEND_FAILED:
            col = C_YEL;
            snprintf(detail, sizeof(detail), "errno %d (%s)", e->a, strerror(e->a));
            break;
        case EV_SPAWNED:
            snprintf(detail, sizeof(detail), "gen %d, pid %d", e->a, e->b);
            break;
        case EV_CHILD_DIED:
            snprintf(detail, sizeof(detail), "gen %d, signal %d", e->a, e->b);
            break;
        case EV_DONE:
            snprintf(detail, sizeof(detail), "%s, from gen %d",
                     e->a ? "duplicate" : "applied", e->b);
            break;
        case EV_RECONNECTED:
            snprintf(detail, sizeof(detail), "after %d tries", e->a);
            break;
        default:
            break;
        }
        printf("  %s%10.1f  %-5u  %-22s  %s" C_RST "\n", col,
               vex_us(s, e->cycles - t0), e->req_id, kind_name(e->kind), detail);
    }
}

static result_t run_once(const char *bindir, int point, int hit, int dedup, int count, int show)
{
    result_t r;
    memset(&r, 0, sizeof(r));
    r.point = point;
    r.hit = hit;
    r.dedup = dedup;
    r.count = count;
    r.client_state = -1;

    vex_state_t *s = vex_attach(1);
    if (s == NULL) {
        r.exit_code = -1;
        return r;
    }
    vex_reset(s);
    s->arm_point = point;
    s->arm_hit = (uint32_t)hit;

    char *sup_args[] = { dedup ? "-d" : NULL, NULL, NULL };
    char actuator_path[PATH_MAX];
    snprintf(actuator_path, sizeof(actuator_path), "%s/actuator", bindir);
    if (dedup) {
        sup_args[1] = actuator_path;
    } else {
        sup_args[0] = actuator_path;
    }
    pid_t sup = start_prog(bindir, "supervisor", sup_args);
    if (sup == -1 || wait_for_service() != 0) {
        fprintf(stderr, "vex: actuator did not come up\n");
        r.exit_code = -1;
        return r;
    }

    char nbuf[16];
    snprintf(nbuf, sizeof(nbuf), "%d", count);
    char *ctl_args[] = { "-n", nbuf, NULL };
    pid_t ctl = start_prog(bindir, "controller", ctl_args);
    int status = 0;
    waitpid(ctl, &status, 0);
    r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    kill(sup, SIGTERM);
    waitpid(sup, NULL, 0);

    /* Audit the ledger. */
    for (int id = 1; id <= count; id++) {
        if (s->effects[id] > 1) {
            r.duplicates++;
        } else if (s->effects[id] == 0) {
            r.lost++;
        }
    }

    /* Find the fault, the client's state at that instant and the recovery. */
    uint64_t t_kill = 0;
    uint32_t kill_req = 0;
    unsigned n = s->nevents < VEX_MAX_EVENTS ? s->nevents : VEX_MAX_EVENTS;
    for (unsigned i = 0; i < n; i++) {
        vex_event_t *e = &s->events[i];
        if (e->kind == EV_CLIENT_STATE) {
            r.client_state = e->a;
        }
        if (e->kind == EV_KILLED) {
            r.fired = 1;
            t_kill = e->cycles;
            kill_req = e->req_id;
        }
        if (t_kill && e->kind == EV_DONE &&
            (kill_req == 0 || e->req_id == kill_req) && r.recovery_us == 0.0) {
            r.recovery_us = vex_us(s, e->cycles - t_kill);
        }
    }

    if (show) {
        printf("\n" C_BOLD "vex run" C_RST "  fault: crash actuator at " C_BOLD "%s" C_RST
               " (hit %d)   dedup: %s   requests: %d\n\n",
               vex_point_name(point), hit, dedup ? C_GRN "on" C_RST : C_RED "off" C_RST, count);
        print_timeline(s, kill_req ? kill_req : 0);
        printf("\n");
        for (int id = 1; id <= count; id++) {
            if (s->effects[id] > 1) {
                printf("  " C_RED C_BOLD "DUPLICATE" C_RST "  request %d moved the brake %u times"
                       " (total pressure %d, expected %d)\n",
                       id, s->effects[id], s->pressure_total, count * 5);
            }
        }
        if (r.duplicates == 0 && r.lost == 0) {
            printf("  " C_GRN C_BOLD "PASS" C_RST "  every request moved the brake exactly once"
                   " (total pressure %d)\n", s->pressure_total);
        }
        if (r.fired) {
            printf("  controller at fault: %s   recovery: %.1f us\n",
                   vex_state_name(r.client_state), r.recovery_us);
        }
        printf("\n");
    }
    munmap(s, sizeof(*s));
    return r;
}

static int cmd_run(int argc, char **argv)
{
    const char *bindir = ".";
    int point = VEX_PT_POST_EFFECT, hit = 3, dedup = 0, count = 6;
    int opt;
    optind = 1;
    while ((opt = getopt(argc, argv, "P:a:dn:B:q")) != -1) {
        switch (opt) {
        case 'P': point = parse_point(optarg); break;
        case 'a': hit = atoi(optarg); break;
        case 'd': dedup = 1; break;
        case 'n': count = atoi(optarg); break;
        case 'B': bindir = optarg; break;
        case 'q': quiet = 1; break;
        default: return 1;
        }
    }
    result_t r = run_once(bindir, point, hit, dedup, count, !quiet);
    return r.duplicates ? 1 : 0;
}

static int cmd_matrix(int argc, char **argv)
{
    const char *bindir = ".";
    const char *json = NULL;
    int count = 10;
    int opt;
    optind = 1;
    while ((opt = getopt(argc, argv, "n:B:j:")) != -1) {
        switch (opt) {
        case 'n': count = atoi(optarg); break;
        case 'B': bindir = optarg; break;
        case 'j': json = optarg; break;
        default: return 1;
        }
    }

    FILE *jf = json ? fopen(json, "w") : NULL;
    if (jf) {
        fprintf(jf, "{\"count\":%d,\"runs\":[\n", count);
    }

    printf("\n" C_BOLD "vex matrix" C_RST "  %d requests per run, one crash per run,"
           " every point x every message\n\n", count);
    printf("  %-12s  %-6s  %5s  %10s  %6s  %-15s  %14s\n",
           "point", "dedup", "runs", "duplicates", "lost", "client at fault", "max recov (us)");

    int first = 1, any_dup_with_dedup = 0;
    for (int dedup = 0; dedup <= 1; dedup++) {
        for (int p = 1; p < VEX_PT_COUNT; p++) {
            int dups = 0, lost = 0, runs = 0, state = -1;
            double worst = 0.0;
            for (int hit = 1; hit <= count; hit++) {
                /* Point A sits between requests, so there are count-1 of them. */
                if (p == VEX_PT_PRE_RECEIVE && hit == count) {
                    continue;
                }
                int h = hit;
                result_t r = run_once(bindir, p, h, dedup, count, 0);
                runs++;
                dups += r.duplicates;
                lost += r.lost;
                if (r.client_state != -1) state = r.client_state;
                if (r.recovery_us > worst) worst = r.recovery_us;
                if (jf) {
                    fprintf(jf, "%s{\"point\":\"%s\",\"hit\":%d,\"dedup\":%d,\"duplicates\":%d,"
                            "\"lost\":%d,\"client_state\":\"%s\",\"recovery_us\":%.1f}",
                            first ? "" : ",\n", vex_point_name(p), h, dedup, r.duplicates,
                            r.lost, vex_state_name(r.client_state), r.recovery_us);
                    first = 0;
                }
            }
            if (dedup && dups) any_dup_with_dedup = 1;
            printf("  %-12s  %-6s  %5d  %s%10d" C_RST "  %6d  %-15s  %14.1f\n",
                   vex_point_name(p), dedup ? "on" : "off", runs,
                   dups ? C_RED C_BOLD : C_GRN, dups, lost, vex_state_name(state), worst);
        }
    }
    if (jf) {
        fprintf(jf, "\n]}\n");
        fclose(jf);
    }
    printf("\n");
    return any_dup_with_dedup ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vex run|matrix [options]\n");
        return 1;
    }
    if (strcmp(argv[1], "run") == 0) {
        return cmd_run(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "matrix") == 0) {
        return cmd_matrix(argc - 1, argv + 1);
    }
    fprintf(stderr, "vex: unknown command %s\n", argv[1]);
    return 1;
}
