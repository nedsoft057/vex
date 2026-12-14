/*
 * vex: crash a QNX server at an exact IPC state and catch duplicate side effects.
 *
 *   vex run    -s "<server cmd>" -c "<client cmd>" -P <point> -a <hit> [options]
 *   vex matrix -s "<server cmd>" -c "<client cmd>" [options]
 *
 * The runner starts the server, waits for vex_ready(), starts the client and
 * supervises both: when the server dies it starts a new generation, exactly as
 * a production supervisor would. When the client exits, Vex audits the ledger
 * the probes wrote: a request whose side effect happened more than once is a
 * DUPLICATE; one the client saw succeed but that never happened is LOST.
 *
 * Exit codes: 0 pass, 1 duplicate or lost effect found, 2 error/timeout/usage,
 * 3 (run only) the armed fault never fired.
 */
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/wait.h>

#include "vex_internal.h"

extern char **environ;

#define C_RST  "\033[0m"
#define C_DIM  "\033[2m"
#define C_BOLD "\033[1m"
#define C_RED  "\033[31m"
#define C_GRN  "\033[32m"
#define C_YEL  "\033[33m"
#define C_CYN  "\033[36m"

static int use_color = 1;
#define COL(c) (use_color ? (c) : "")

/* ------------------------------------------------------------------ config */

typedef struct {
    char  *server_cmd, *client_cmd;
    char **server_argv, **client_argv;
    int    point, hit;
    int    points_mask;       /* matrix: which points */
    int    max_hits;          /* matrix: cap per point */
    int    timeout_ms;
    int    max_restarts;
    int    quiet, verbose;
    const char *json, *junit;
} cfg_t;

typedef enum { R_PASS, R_FAIL, R_NOFIRE, R_ERROR, R_TIMEOUT } status_t;
static const char *status_name[] = { "PASS", "FAIL", "NOFIRE", "ERROR", "TIMEOUT" };

typedef struct {
    int      point, hit;
    status_t status;
    int      fired;
    int      requests, duplicates, lost, unfinished;
    uint32_t dup_ids[8]; int ndup;
    int      client_exit;           /* exit code, or -signal */
    int      server_starts;
    int      client_state;          /* kernel state of the client at the fault */
    double   recovery_us;           /* fault -> client got its reply */
    double   wall_ms;
    char     error[160];
    uint32_t hits[VEX_PT_COUNT];
} result_t;

static char **split_cmd(const char *cmd)
{
    /* whitespace split with simple '...' and "..." quoting */
    size_t n = 0, cap = 8;
    char **argv = calloc(cap, sizeof(char *));
    const char *p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char buf[PATH_MAX]; size_t k = 0; char q = 0;
        while (*p && (q || (*p != ' ' && *p != '\t'))) {
            if (!q && (*p == '\'' || *p == '"')) { q = *p++; continue; }
            if (q && *p == q) { q = 0; p++; continue; }
            if (k < sizeof(buf) - 1) buf[k++] = *p;
            p++;
        }
        buf[k] = 0;
        if (n + 2 > cap) { cap *= 2; argv = realloc(argv, cap * sizeof(char *)); }
        argv[n++] = strdup(buf);
    }
    argv[n] = NULL;
    return argv;
}

static int parse_point(const char *s)
{
    if (!strcmp(s, "A") || !strcmp(s, "a") || !strcmp(s, "pre_receive")) return VEX_PRE_RECEIVE;
    if (!strcmp(s, "B") || !strcmp(s, "b") || !strcmp(s, "pre_effect"))  return VEX_PRE_EFFECT;
    if (!strcmp(s, "C") || !strcmp(s, "c") || !strcmp(s, "post_effect")) return VEX_POST_EFFECT;
    return 0;
}

static double now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void sleep_us(long us)
{
    struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
    nanosleep(&ts, NULL);
}

static pid_t spawn_argv(char **argv)
{
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return pid;
}

static double us_between(const vex_shared_t *s, uint64_t a, uint64_t b)
{
    return s->cycles_per_sec ? (double)(b - a) * 1e6 / (double)s->cycles_per_sec : 0;
}

/* -------------------------------------------------------------- one run */

static unsigned run_counter;
static volatile sig_atomic_t g_stop;          /* set by SIGINT/SIGTERM */
static void on_stop(int sig) { (void)sig; g_stop = 1; }

static void stop_pid(pid_t pid)
{
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
        if (waitpid(pid, NULL, WNOHANG) == pid) return;
        sleep_us(5000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

static int start_server(vex_shared_t *s, const cfg_t *c, pid_t *pid, result_t *r)
{
    s->generation++;
    s->ready_gen = 0;
    *pid = spawn_argv(c->server_argv);
    if (*pid == -1) {
        snprintf(r->error, sizeof(r->error), "cannot start server '%s': %s", c->server_argv[0], strerror(errno));
        return -1;
    }
    r->server_starts++;
    vex_log(s, EV_SERVER_START, 0, (int32_t)s->generation, *pid);
    double t0 = now_ms();
    while (s->ready_gen != s->generation) {
        int st;
        if (waitpid(*pid, &st, WNOHANG) == *pid) {
            snprintf(r->error, sizeof(r->error), "server exited before vex_ready() (%s %d)",
                     WIFSIGNALED(st) ? "signal" : "status", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
            *pid = -1;
            return -1;
        }
        if (g_stop) { snprintf(r->error, sizeof(r->error), "interrupted"); return -1; }
        if (now_ms() - t0 > 5000) {
            snprintf(r->error, sizeof(r->error), "server did not call vex_ready() within 5 s");
            return -1;
        }
        sleep_us(200);
    }
    return 0;
}

static void print_timeline(const vex_shared_t *s, uint32_t focus);

static result_t run_once(const cfg_t *c, int point, int hit, int show)
{
    result_t r;
    memset(&r, 0, sizeof(r));
    r.point = point; r.hit = hit; r.client_state = -1; r.status = R_ERROR;
    double t_start = now_ms();

    char name[64];
    snprintf(name, sizeof(name), "/vex.%d.%u", (int)getpid(), run_counter++);
    shm_unlink(name);
    vex_shared_t *s = vex_shm_open(name, 1);
    if (s == NULL) {
        snprintf(r.error, sizeof(r.error), "cannot create shared memory %s: %s", name, strerror(errno));
        return r;
    }
    s->arm_point = point;
    s->arm_hit = (uint32_t)hit;
    setenv("VEX_SHM", name, 1);

    pid_t spid = -1, cpid = -1;
    int timed_out = 0;
    if (start_server(s, c, &spid, &r) != 0) {
        stop_pid(spid);
        goto audit;
    }
    cpid = spawn_argv(c->client_argv);
    if (cpid == -1) {
        snprintf(r.error, sizeof(r.error), "cannot start client '%s': %s", c->client_argv[0], strerror(errno));
        stop_pid(spid);
        goto audit;
    }

    for (;;) {
        int st;
        pid_t w = waitpid(-1, &st, WNOHANG);
        if (w == spid) {
            vex_log(s, EV_SERVER_DIED, 0, (int32_t)s->generation, WIFSIGNALED(st) ? WTERMSIG(st) : -WEXITSTATUS(st));
            spid = -1;
            if (r.server_starts > c->max_restarts) {
                snprintf(r.error, sizeof(r.error), "server died %d times, restart budget exhausted", r.server_starts);
                break;
            }
            if (start_server(s, c, &spid, &r) != 0) break;
            continue;
        }
        if (w == cpid) {
            r.client_exit = WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
            vex_log(s, EV_CLIENT_EXIT, 0, r.client_exit, 0);
            cpid = -1;
            break;
        }
        if (g_stop) { snprintf(r.error, sizeof(r.error), "interrupted"); break; }
        if (now_ms() - t_start > c->timeout_ms) {
            timed_out = 1;
            snprintf(r.error, sizeof(r.error), "timed out after %d ms (a client or server hung)", c->timeout_ms);
            break;
        }
        sleep_us(250);
    }
    if (cpid > 0) { kill(cpid, SIGKILL); waitpid(cpid, NULL, 0); }
    stop_pid(spid);

audit:
    memcpy(r.hits, s->hits, sizeof(r.hits));
    r.fired = (int)s->fired;
    for (uint32_t id = 0; id < VEX_MAX_REQ; id++) {
        if (s->requested[id]) r.requests++;
        if (s->effects[id] > 1) {
            r.duplicates++;
            if (r.ndup < 8) r.dup_ids[r.ndup++] = id;
        }
        if (s->done_ok[id] && s->effects[id] == 0) r.lost++;
        if (s->requested[id] && !s->done_ok[id]) r.unfinished++;
    }
    /* fault: client state and recovery */
    uint64_t t_kill = 0; uint32_t kreq = 0;
    unsigned n = s->nevents < VEX_MAX_EVENTS ? s->nevents : VEX_MAX_EVENTS;
    for (unsigned i = 0; i < n; i++) {
        const vex_event_t *e = &s->events[i];
        if (e->kind == EV_CLIENT_STATE) r.client_state = e->a;
        if (e->kind == EV_KILLED) { t_kill = e->cycles; kreq = e->req; }
        if (t_kill && e->kind == EV_DONE && e->req == kreq && r.recovery_us == 0) r.recovery_us = us_between(s, t_kill, e->cycles);
    }
    if (timed_out) r.status = R_TIMEOUT;
    else if (r.error[0]) r.status = R_ERROR;
    else if (r.duplicates || r.lost) r.status = R_FAIL;
    else if (r.client_exit != 0 || r.unfinished) {
        r.status = R_ERROR;
        snprintf(r.error, sizeof(r.error), "client exited %d with %d unfinished request(s)", r.client_exit, r.unfinished);
    }
    else if (point && !r.fired) r.status = R_NOFIRE;
    else r.status = R_PASS;
    r.wall_ms = now_ms() - t_start;

    if (show) {
        printf("\n%svex run%s  fault: %s%s%s", COL(C_BOLD), COL(C_RST), COL(C_BOLD),
               point ? vex_point_name(point) : "none", COL(C_RST));
        if (point) printf(" (hit %d)", hit);
        printf("   server starts: %d   requests: %d\n\n", r.server_starts, r.requests);
        print_timeline(s, kreq);
        printf("\n");
        for (int i = 0; i < r.ndup; i++)
            printf("  %s%sDUPLICATE%s  request %u was applied %u times\n", COL(C_RED), COL(C_BOLD), COL(C_RST), r.dup_ids[i], s->effects[r.dup_ids[i]]);
        if (r.lost) printf("  %s%sLOST%s  %d request(s) reported done but never applied\n", COL(C_RED), COL(C_BOLD), COL(C_RST), r.lost);
        if (r.fired) printf("  client at fault: %s   recovery: %.1f us\n", vex_state_name(r.client_state), r.recovery_us);
        const char *col = r.status == R_PASS ? C_GRN : r.status == R_NOFIRE ? C_YEL : C_RED;
        printf("  %s%s%s%s", COL(col), COL(C_BOLD), status_name[r.status], COL(C_RST));
        if (r.error[0]) printf("  %s", r.error);
        else if (r.status == R_PASS) printf("  every request applied exactly once");
        else if (r.status == R_NOFIRE) printf("  the point was reached %u time(s); hit %d never happened", r.hits[point], hit);
        printf("\n\n");
    }
    munmap(s, sizeof(*s));
    shm_unlink(name);
    return r;
}

static const char *ev_name(int k)
{
    switch (k) {
    case EV_SERVER_START: return "server started";
    case EV_SERVER_READY: return "server ready";
    case EV_SERVER_DIED:  return "server died";
    case EV_REQUEST:      return "request";
    case EV_RECEIVED:     return "received";
    case EV_EFFECT:       return "EFFECT APPLIED";
    case EV_DONE:         return "reply received";
    case EV_DONE_FAIL:    return "request failed";
    case EV_KILLED:       return "VEX: SIGKILL";
    case EV_CLIENT_STATE: return "client state";
    case EV_CLIENT_EXIT:  return "client exited";
    default:              return "?";
    }
}

static void print_timeline(const vex_shared_t *s, uint32_t focus)
{
    unsigned n = s->nevents < VEX_MAX_EVENTS ? s->nevents : VEX_MAX_EVENTS;
    uint64_t t0 = n ? s->events[0].cycles : 0;
    static uint32_t seen[VEX_MAX_REQ];
    memset(seen, 0, sizeof(seen));
    printf("%s  %10s  %-5s  %-18s  %s%s\n", COL(C_DIM), "t (us)", "req", "event", "detail", COL(C_RST));
    for (unsigned i = 0; i < n; i++) {
        const vex_event_t *e = &s->events[i];
        if (e->kind == EV_EFFECT && e->req < VEX_MAX_REQ) seen[e->req]++;
        if (focus && e->req && (e->req + 2 < focus || e->req > focus + 1)) continue;
        char d[96] = ""; const char *col = "";
        switch (e->kind) {
        case EV_SERVER_START: snprintf(d, sizeof d, "gen %d, pid %d", e->a, e->b); break;
        case EV_SERVER_READY: snprintf(d, sizeof d, "gen %d", e->a); break;
        case EV_SERVER_DIED:  snprintf(d, sizeof d, "gen %d, %s %d", e->a, e->b >= 0 ? "signal" : "exit", e->b >= 0 ? e->b : -e->b); break;
        case EV_RECEIVED:     snprintf(d, sizeof d, "gen %d", e->b); break;
        case EV_EFFECT:
            col = seen[e->req] > 1 ? C_RED : C_GRN;
            snprintf(d, sizeof d, "gen %d, value %d%s", e->a, e->b, seen[e->req] > 1 ? "   <-- AGAIN" : ""); break;
        case EV_KILLED:       col = C_YEL; snprintf(d, sizeof d, "at %s, hit %d", vex_point_name(e->a), e->b); break;
        case EV_CLIENT_STATE: col = C_CYN; snprintf(d, sizeof d, "client is %s", vex_state_name(e->a)); break;
        case EV_DONE_FAIL:    col = C_YEL; break;
        case EV_CLIENT_EXIT:  snprintf(d, sizeof d, "status %d", e->a); break;
        default: break;
        }
        printf("  %s%10.1f  %-5u  %-18s  %s%s\n", COL(col), us_between(s, t0, e->cycles), e->req, ev_name(e->kind), d, COL(C_RST));
    }
}

/* --------------------------------------------------------------- reports */

static const char *json_esc(const char *in)
{
    static char out[512];
    size_t k = 0;
    for (; *in && k < sizeof(out) - 7; in++) {
        unsigned char ch = (unsigned char)*in;
        if (ch == '"' || ch == '\\') { out[k++] = '\\'; out[k++] = (char)ch; }
        else if (ch < 0x20) k += (size_t)snprintf(out + k, 7, "\\u%04x", ch);
        else out[k++] = (char)ch;
    }
    out[k] = 0;
    return out;
}

static void json_run(FILE *f, const result_t *r, int first)
{
    fprintf(f, "%s{\"point\":\"%s\",\"hit\":%d,\"status\":\"%s\",\"fired\":%d,\"requests\":%d,"
               "\"duplicates\":%d,\"lost\":%d,\"unfinished\":%d,\"client_exit\":%d,\"server_starts\":%d,"
               "\"client_state\":\"%s\",\"recovery_us\":%.1f,\"wall_ms\":%.1f,\"error\":\"%s\"}",
            first ? "" : ",\n", vex_point_name(r->point), r->hit, status_name[r->status], r->fired, r->requests,
            r->duplicates, r->lost, r->unfinished, r->client_exit, r->server_starts,
            vex_state_name(r->client_state), r->recovery_us, r->wall_ms, json_esc(r->error));
}

static void junit_write(const char *path, result_t *rs, int n)
{
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return; }
    int fails = 0, errs = 0;
    for (int i = 0; i < n; i++) { if (rs[i].status == R_FAIL) fails++; if (rs[i].status == R_ERROR || rs[i].status == R_TIMEOUT) errs++; }
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuite name=\"vex\" tests=\"%d\" failures=\"%d\" errors=\"%d\">\n", n, fails, errs);
    for (int i = 0; i < n; i++) {
        const result_t *r = &rs[i];
        fprintf(f, "  <testcase classname=\"vex.%s\" name=\"%s hit %d\" time=\"%.3f\">", vex_point_name(r->point), vex_point_name(r->point), r->hit, r->wall_ms / 1000);
        if (r->status == R_FAIL) fprintf(f, "<failure message=\"%d duplicate, %d lost\"/>", r->duplicates, r->lost);
        if (r->status == R_ERROR || r->status == R_TIMEOUT) fprintf(f, "<error message=\"%s\"/>", json_esc(r->error));
        fprintf(f, "</testcase>\n");
    }
    fprintf(f, "</testsuite>\n");
    fclose(f);
}

/* ---------------------------------------------------------------- commands */

static void usage(void)
{
    fprintf(stderr,
        "usage:\n"
        "  vex run    -s \"<server cmd>\" -c \"<client cmd>\" -P A|B|C -a <hit> [opts]\n"
        "  vex matrix -s \"<server cmd>\" -c \"<client cmd>\" [-P A,B,C] [--max-hits N] [opts]\n"
        "options:\n"
        "  -s, --server CMD     program that acts on requests (calls vex_ready/vex_point/vex_effect)\n"
        "  -c, --client CMD     program that sends requests and retries (calls vex_request/vex_done)\n"
        "  -P, --point P        A=pre_receive, B=pre_effect, C=post_effect (matrix: comma list, default all)\n"
        "  -a, --hit N          crash on the Nth time the point is reached (run only)\n"
        "  -t, --timeout MS     per-run timeout, default 10000\n"
        "  -r, --restarts N     server restart budget per run, default 5\n"
        "  -j, --json FILE      write results as JSON\n"
        "  -J, --junit FILE     write results as JUnit XML (for CI)\n"
        "  -m, --max-hits N     matrix: crash at most N hits per point\n"
        "  -q, --quiet          no timeline / table colours\n"
        "      --no-color\n");
}

static int parse(int argc, char **argv, cfg_t *c)
{
    static struct option lo[] = {
        {"server", 1, 0, 's'}, {"client", 1, 0, 'c'}, {"point", 1, 0, 'P'}, {"hit", 1, 0, 'a'},
        {"timeout", 1, 0, 't'}, {"restarts", 1, 0, 'r'}, {"json", 1, 0, 'j'}, {"junit", 1, 0, 'J'},
        {"max-hits", 1, 0, 'm'}, {"quiet", 0, 0, 'q'}, {"no-color", 0, 0, 'N'}, {"help", 0, 0, 'h'}, {0, 0, 0, 0}};
    memset(c, 0, sizeof(*c));
    c->timeout_ms = 10000; c->max_restarts = 5; c->points_mask = 0; c->max_hits = 1000;
    int o;
    optind = 1;
    while ((o = getopt_long(argc, argv, "s:c:P:a:t:r:j:J:m:qh", lo, NULL)) != -1) {
        switch (o) {
        case 's': c->server_cmd = optarg; break;
        case 'c': c->client_cmd = optarg; break;
        case 'P': {
            char *dup = strdup(optarg), *tok, *save = NULL;
            for (tok = strtok_r(dup, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                int p = parse_point(tok);
                if (!p && strcmp(tok, "all")) { fprintf(stderr, "vex: unknown point '%s'\n", tok); return -1; }
                c->points_mask |= p ? (1 << p) : 0xE;
                c->point = p;
            }
            free(dup); break; }
        case 'a': c->hit = atoi(optarg); break;
        case 't': c->timeout_ms = atoi(optarg); break;
        case 'r': c->max_restarts = atoi(optarg); break;
        case 'j': c->json = optarg; break;
        case 'J': c->junit = optarg; break;
        case 'm': c->max_hits = atoi(optarg); break;
        case 'q': c->quiet = 1; break;
        case 'N': use_color = 0; break;
        default: return -1;
        }
    }
    if (!c->server_cmd || !c->client_cmd) { fprintf(stderr, "vex: both --server and --client are required\n"); return -1; }
    c->server_argv = split_cmd(c->server_cmd);
    c->client_argv = split_cmd(c->client_cmd);
    if (!c->server_argv[0] || !c->client_argv[0]) { fprintf(stderr, "vex: empty command\n"); return -1; }
    if (c->timeout_ms <= 0 || c->max_restarts < 0 || c->max_hits <= 0) { fprintf(stderr, "vex: bad numeric option\n"); return -1; }
    if (!c->points_mask) c->points_mask = 0xE;
    return 0;
}

static int cmd_run(int argc, char **argv)
{
    cfg_t c;
    if (parse(argc, argv, &c) != 0) { usage(); return 2; }
    if (c.point && c.hit <= 0) { fprintf(stderr, "vex: --hit must be >= 1\n"); return 2; }
    if (!c.point) c.hit = 0;
    result_t r = run_once(&c, c.point, c.hit, !c.quiet);
    if (c.quiet) printf("%s %s hit %d dup %d lost %d state %s\n", status_name[r.status], vex_point_name(r.point), r.hit, r.duplicates, r.lost, vex_state_name(r.client_state));
    if (c.json) { FILE *f = fopen(c.json, "w"); if (f) { json_run(f, &r, 1); fputc('\n', f); fclose(f); } }
    if (c.junit) junit_write(c.junit, &r, 1);
    if (g_stop) return 130;
    switch (r.status) { case R_PASS: return 0; case R_FAIL: return 1; case R_NOFIRE: return 3; default: return 2; }
}

static int cmd_matrix(int argc, char **argv)
{
    cfg_t c;
    if (parse(argc, argv, &c) != 0) { usage(); return 2; }
    double t0 = now_ms();

    /* 1. a clean run tells us how many times each point is reached */
    result_t base = run_once(&c, 0, 0, 0);
    if (g_stop) return 130;
    if (base.status != R_PASS) {
        fprintf(stderr, "vex: the clean baseline run did not pass (%s: %s)\n", status_name[base.status], base.error);
        return 2;
    }
    if (!c.quiet)
        printf("\n%svex matrix%s  baseline: %d requests, points reached A=%u B=%u C=%u\n\n", COL(C_BOLD), COL(C_RST),
               base.requests, base.hits[1], base.hits[2], base.hits[3]);

    int cap = 0;
    for (int p = 1; p < VEX_PT_COUNT; p++) if (c.points_mask & (1 << p)) cap += (int)base.hits[p];
    result_t *rs = calloc(cap + 1, sizeof(result_t)); int n = 0;
    int any_fail = 0, any_err = 0;
    if (!c.quiet)
        printf("  %-12s  %5s  %5s  %10s  %5s  %6s  %-15s  %14s\n", "point", "runs", "pass", "duplicates", "lost", "errors", "client at fault", "max recov (us)");
    for (int p = 1; p < VEX_PT_COUNT; p++) {
        if (!(c.points_mask & (1 << p))) continue;
        int hits = (int)base.hits[p];
        if (p == VEX_PRE_RECEIVE && hits > 0) hits--;     /* the last A has no next request */
        if (hits > c.max_hits) hits = c.max_hits;
        int pass = 0, dupruns = 0, lost = 0, errs = 0, st = -1, mixed = 0; double worst = 0;
        for (int h = 1; h <= hits; h++) {
            if (g_stop) break;
            result_t r = run_once(&c, p, h, 0);
            rs[n++] = r;
            if (r.status == R_PASS) pass++;
            if (r.duplicates) dupruns++;
            lost += r.lost;
            if (r.status == R_ERROR || r.status == R_TIMEOUT) { errs++; if (c.quiet) fprintf(stderr, "vex: %s hit %d: %s\n", vex_point_name(p), h, r.error); }
            if (r.client_state != -1) { if (st != -1 && st != r.client_state) mixed = 1; st = r.client_state; }
            if (r.recovery_us > worst) worst = r.recovery_us;
        }
        if (dupruns || lost) any_fail = 1;
        if (errs) any_err = 1;
        if (!c.quiet)
            printf("  %-12s  %5d  %5d  %s%10d%s  %5d  %6d  %-15s  %14.1f\n", vex_point_name(p), hits, pass,
                   COL(dupruns ? C_RED : C_GRN), dupruns, COL(C_RST), lost, errs, mixed ? "mixed" : vex_state_name(st), worst);
    }
    double wall = now_ms() - t0;
    if (!c.quiet) {
        printf("\n  %d crash runs in %.1f s.  ", n, wall / 1000);
        if (any_fail) printf("%s%sFAIL%s  a retry applied a side effect twice (or lost one).\n\n", COL(C_RED), COL(C_BOLD), COL(C_RST));
        else if (any_err) printf("%s%sERROR%s  some runs could not complete, see the JSON report.\n\n", COL(C_YEL), COL(C_BOLD), COL(C_RST));
        else printf("%s%sPASS%s  every request applied exactly once at every crash point.\n\n", COL(C_GRN), COL(C_BOLD), COL(C_RST));
    } else {
        printf("%s runs=%d fail=%d err=%d wall_ms=%.0f\n", any_fail ? "FAIL" : any_err ? "ERROR" : "PASS", n, any_fail, any_err, wall);
    }
    if (c.json) {
        FILE *f = fopen(c.json, "w");
        if (f) {
            fprintf(f, "{\"baseline_requests\":%d,\"wall_ms\":%.1f,\"runs\":[\n", base.requests, wall);
            for (int i = 0; i < n; i++) json_run(f, &rs[i], i == 0);
            fprintf(f, "\n]}\n"); fclose(f);
        }
    }
    if (c.junit) junit_write(c.junit, rs, n);
    free(rs);
    if (g_stop) { fprintf(stderr, "vex: interrupted, %d run(s) done, children stopped and shared memory removed\n", n); return 130; }
    return any_fail ? 1 : any_err ? 2 : 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (!isatty(1)) use_color = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) { usage(); return argc < 2 ? 2 : 0; }
    if (!strcmp(argv[1], "run")) return cmd_run(argc - 1, argv + 1);
    if (!strcmp(argv[1], "matrix")) return cmd_matrix(argc - 1, argv + 1);
    fprintf(stderr, "vex: unknown command '%s'\n", argv[1]);
    usage();
    return 2;
}
