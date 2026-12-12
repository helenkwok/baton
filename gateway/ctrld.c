/*
 * ctrld - PI control loop on the gateway: holds one measured point at a setpoint by commanding another point
 * through the priority array, at a fixed real-time priority, and measures how late each cycle starts.
 *
 * The loop is an equipment with protocol "control" in the point file (generated into points.conf and
 * connections.conf by tools/pointgen). ctrld serves its points the way modbusd serves a drive:
 *   <loop>/enable      writable on/off; the loop runs only while it is on and a setpoint is commanded
 *   <loop>/setpoint    writable, in the measured point's units (mode=reset: the target it computes, read-only in effect)
 *   <loop>/output      what the loop commands, in the commanded point's units (0 while off)
 *   <loop>/latency     how late the cycle started, worst of the last minute, microseconds
 * and its connections.conf entry names the rest:
 *   measured=<path> command=<path> priority=<1..16> kp=<..> ki=<..> period-ms=<..> deadband=<..>
 * or, for an open-loop reset (e.g. hot-water temperature from the outdoor temperature):
 *   mode=reset measured=<path> command=<path> priority=<..> x1=<..> y1=<..> x2=<..> y2=<..> period-ms=<..> deadband=<..>
 *   the command is y1 at or below x1, y2 at or above x2 and on the straight line between, within its limits.
 * or trim and respond (ASHRAE Guideline 36, trimrespond.h), the loads' requests driving the command with the reset
 * line above as its ceiling:
 *   mode=trim-respond measured=<path> command=<path> x1.. y2 (the ceiling) requests=<path>[,<path>..] sp-min=<..>
 *   trim=<..> respond=<..> respond-max=<..> ignore=<..> step-s=<..> delay-s=<..> priority=<..> period-ms=<..>
 *   it starts at the ceiling, holds there for delay-s, then every step-s trims and, with more than ignore requests,
 *   also responds (respond per request above ignore, at most respond-max). While overridden it holds its value.
 *   With device=<path> (Guideline 36's "Device", e.g. the plant enable below) it runs only while that point is on,
 *   and starts again from the ceiling each time the device comes on.
 * or the hot-water plant's enable (ASHRAE Guideline 36 5.21.2, plantenable.h), commanding an on/off point:
 *   mode=plant-enable measured=<outdoor temperature> command=<run command> requests=<path>[,<path>..]
 *   lockout=<HW-LOT> lockout-db=<..> ignore=<..> min-on-s=<..> min-off-s=<..> no-request-s=<..> priority=<..>
 *   <loop>/setpoint shows the lockout temperature, <loop>/output 1 while the plant is enabled; <loop>/enable is the
 *   plant's enable schedule (off: the loop stops and relinquishes its priority).
 *   With pump=<the plant pump's run command> proof=<path>[,<path>..] [overrun-s=180] it also runs the plant's
 *   dedicated pump (plantenable.h, ps_update): the pump starts with the plant, the heat pump is enabled only while
 *   every proof point (e.g. the pump's status and a flow switch) reads ok and on, and the pump runs on for overrun-s
 *   after the heat pump stops, also when the schedule turns the loop off. Both are written at the loop's priority.
 *   <loop>/output stays 1 while the plant is enabled, whether or not the heat pump is still waiting for flow. When
 *   ctrld itself is stopped, both slots are handed back at once (no run-on).
 *
 * Every cycle (a POSIX timer; a high-resolution one on QNX when the process has the high_resolution_timer
 * ability): read the measured point, compute u = kp*e + integral(ki*e), and write "<u>@<priority>" to the
 * commanded point when u moved by at least the deadband. A priority low in the array (16 by default) means any
 * operator or BMS command overrides the loop; while overridden, the loop tracks the command that won, so it
 * takes over again without a bump when the override is relinquished. The integral stops at the commanded
 * point's limits (anti-windup). If the measured point is not ok (stale, comm-failure), the loop holds its last
 * output. When disabled, it relinquishes its priority.
 *
 * SIGUSR1 writes the last hour of cycles (time, setpoint, measured, output, winning priority, start latency,
 * compute time) as CSV to the -o file, from an ordinary-priority thread.
 *
 * usage: ctrld -c points.conf -k connections.conf -n <loop> [-P priority] [-o trace.csv] [-v]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "bms.h"
#include "plantenable.h"
#include "trimrespond.h"

#define MAX_REQ 8

enum role { R_ENABLE, R_SETPOINT, R_OUTPUT, R_LATENCY, R_N };
static const char *const role_names[R_N] = {"enable", "setpoint", "output", "latency"};

static int own_fd[R_N] = {-1, -1, -1, -1};
static char own_path[R_N][96];
static double cmd_min = -INFINITY, cmd_max = INFINITY;
static int verbose, cmd_bool;

/* one cycle, kept for the trace */
struct cycle {
    int64_t t_ms;       /* CLOCK_REALTIME, ms */
    float sp, pv, u;
    int8_t prio, run;
    uint32_t late_us, busy_us;
};
#define TRACE_N 3600
static struct cycle trace[TRACE_N];
static volatile uint32_t trace_n;       /* total cycles recorded; trace[(trace_n - 1) % TRACE_N] is the newest */
static const char *trace_file;

static uint64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int split_tabs(char *line, char **col, int max)
{
    int n = 0;
    char *save, *tok = strtok_r(line, "\t\n", &save);
    while (tok && n < max) {
        col[n++] = tok;
        tok = strtok_r(NULL, "\t\n", &save);
    }
    return n;
}

static int open_point(const char *path, int flags)
{
    char full[160];
    snprintf(full, sizeof full, "%s/%s", BMS_PREFIX, path);
    int fd = open(full, flags);
    if (fd == -1)
        fprintf(stderr, "ctrld: %s: %s (is bmsd running?)\n", full, strerror(errno));
    return fd;
}

/* the loop's own points, and the commanded point's limits */
static int load_points(const char *file, const char *loop, const char *command)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "ctrld: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#')
            continue;
        char *col[13];
        if (split_tabs(line, col, 13) != 13)
            continue;
        if (!strcmp(col[0], command)) {
            if (strcmp(col[9], "-"))
                cmd_min = strtod(col[9], NULL);
            if (strcmp(col[10], "-"))
                cmd_max = strtod(col[10], NULL);
        }
        if (strcmp(col[2], "control") || strcmp(col[3], loop))
            continue;
        for (int r = 0; r < R_N; r++)
            if (!strcmp(col[5], role_names[r])) {
                snprintf(own_path[r], sizeof own_path[r], "%s", col[0]);
                if ((own_fd[r] = open_point(col[0], O_RDONLY)) == -1) {
                    fclose(f);
                    return -1;
                }
            }
    }
    fclose(f);
    for (int r = 0; r < R_N; r++)
        if (own_fd[r] == -1) {
            fprintf(stderr, "ctrld: loop %s has no %s point in %s\n", loop, role_names[r], file);
            return -1;
        }
    return 0;
}

/* connections.conf: "<name>\tkey=value key=value ..." */
static int load_connection(const char *file, const char *conn, char *kv, size_t kvlen)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "ctrld: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    int found = -1;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (line[0] == '#' || !tab)
            continue;
        *tab = '\0';
        if (!strcmp(line, conn)) {
            snprintf(kv, kvlen, " %s", tab + 1);
            char *nl = strchr(kv, '\n');
            if (nl)
                *nl = ' ';
            found = 0;
            break;
        }
    }
    fclose(f);
    if (found)
        fprintf(stderr, "ctrld: connection %s not in %s\n", conn, file);
    return found;
}

static const char *kv_get(const char *kv, const char *key, char *buf, size_t n)
{
    char pat[64];
    snprintf(pat, sizeof pat, " %s=", key);
    const char *s = strstr(kv, pat);
    if (!s)
        return NULL;
    s += strlen(pat);
    size_t len = strcspn(s, " ");
    if (len >= n)
        len = n - 1;
    memcpy(buf, s, len);
    buf[len] = '\0';
    return buf;
}

static void push(int r, double v, int quality)
{
    struct bms_update u = {.value = v, .quality = quality};
    int rc = devctl(own_fd[r], DCMD_BMS_UPDATE, &u, sizeof u, NULL);
    if (rc != EOK && verbose)
        fprintf(stderr, "ctrld: update %s: %s\n", own_path[r], strerror(rc));
}

/* "<value>@<priority>" or "null@<priority>" through bmsd's text interface: same rules and audit as any writer */
static int command(int fd, const char *path, double v, int prio, int relinquish)
{
    char buf[48];
    /* an on/off point takes 0 or 1 (bmsd refuses "1.00" there) */
    int n = relinquish ? snprintf(buf, sizeof buf, "null@%d#ctrld", prio)
          : cmd_bool ? snprintf(buf, sizeof buf, "%d@%d#ctrld", v != 0, prio)
          : snprintf(buf, sizeof buf, "%.2f@%d#ctrld", v, prio);
    if (lseek(fd, 0, SEEK_SET) == -1 || write(fd, buf, (size_t)n) != n) {
        fprintf(stderr, "ctrld: write %s %s: %s\n", path, buf, strerror(errno));
        return -1;
    }
    return 0;
}

static volatile int stop;

static void *trace_thread(void *arg)
{
    sigset_t *set = arg;
    for (;;) {
        int sig;
        if (sigwait(set, &sig))
            continue;
        if (sig != SIGUSR1) {
            stop = 1;                   /* the loop sees it at its next cycle */
            return NULL;
        }
        FILE *f = trace_file ? fopen(trace_file, "w") : NULL;
        if (!f) {
            fprintf(stderr, "ctrld: trace: %s\n", trace_file ? strerror(errno) : "no -o file");
            continue;
        }
        uint32_t n = trace_n, first = n > TRACE_N ? n - TRACE_N : 0;
        fprintf(f, "time_ms,setpoint,measured,output,winning_priority,running,start_latency_us,compute_us\n");
        for (uint32_t i = first; i < n; i++) {
            const struct cycle *c = &trace[i % TRACE_N];
            fprintf(f, "%lld,%.3f,%.3f,%.3f,%d,%d,%u,%u\n", (long long)c->t_ms, c->sp, c->pv, c->u, c->prio, c->run,
                    c->late_us, c->busy_us);
        }
        fclose(f);
        fprintf(stderr, "ctrld: wrote %u cycles to %s\n", n - first, trace_file);
    }
}

int main(int argc, char **argv)
{
    const char *pconf = NULL, *kconf = NULL, *loop = NULL;
    int prio = 0, opt;
    while ((opt = getopt(argc, argv, "c:k:n:P:o:v")) != -1) {
        switch (opt) {
        case 'c': pconf = optarg; break;
        case 'k': kconf = optarg; break;
        case 'n': loop = optarg; break;
        case 'P': prio = atoi(optarg); break;
        case 'o': trace_file = optarg; break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (!pconf || !kconf || !loop)
        goto usage;

    char kv[512], measured[96] = "", target[96] = "", buf[64];
    if (load_connection(kconf, loop, kv, sizeof kv))
        return 1;
    if (!kv_get(kv, "measured", measured, sizeof measured) || !kv_get(kv, "command", target, sizeof target)) {
        fprintf(stderr, "ctrld: %s needs measured= and command= in %s\n", loop, kconf);
        return 1;
    }
    int out_prio = kv_get(kv, "priority", buf, sizeof buf) ? atoi(buf) : 16;
    double kp = kv_get(kv, "kp", buf, sizeof buf) ? strtod(buf, NULL) : 0.0;
    double ki = kv_get(kv, "ki", buf, sizeof buf) ? strtod(buf, NULL) : 0.0;
    unsigned period_ms = kv_get(kv, "period-ms", buf, sizeof buf) ? (unsigned)atoi(buf) : 1000;
    double deadband = kv_get(kv, "deadband", buf, sizeof buf) ? strtod(buf, NULL) : 0.0;
    /* mode=reset: no PI, the command is a line through (x1, y1) and (x2, y2) of the measured point, flat outside */
    char mode[24] = "pi";
    kv_get(kv, "mode", mode, sizeof mode);
    int trm = !strcmp(mode, "trim-respond"), pen = !strcmp(mode, "plant-enable");
    int reset = !strcmp(mode, "reset") || trm;     /* both compute the reset line; trim-respond uses it as ceiling */
    double rx1 = kv_get(kv, "x1", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
    double ry1 = kv_get(kv, "y1", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
    double rx2 = kv_get(kv, "x2", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
    double ry2 = kv_get(kv, "y2", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
    if (reset && !(rx1 < rx2) ) {      /* also false for NaN */
        fprintf(stderr, "ctrld: %s: mode=%s needs x1 < x2, y1 and y2\n", loop, mode);
        return 1;
    }
    if (strcmp(mode, "pi") && strcmp(mode, "reset") && !trm && !pen) {
        fprintf(stderr, "ctrld: %s: mode must be pi, reset, trim-respond or plant-enable\n", loop);
        return 1;
    }
    /* trim and respond, plant enable: the request points, summed, and Guideline 36's parameters */
    char reqs[384] = "", *req_path[MAX_REQ], device[96] = "";
    int nreq = 0;
    struct trim_respond tr = {0};
    struct plant_enable pe = {0};
    struct plant_seq ps = {0};
    char pump[96] = "", proofs[256] = "", *proof_path[MAX_REQ];
    int nproof = 0;
    double sp_min = NAN;
    if (trm || pen) {
        kv_get(kv, "requests", reqs, sizeof reqs);
        for (char *save = NULL, *p = strtok_r(reqs, ",", &save); p && nreq < MAX_REQ; p = strtok_r(NULL, ",", &save))
            req_path[nreq++] = p;
    }
    if (pen) {
        cmd_bool = 1;
        pe.lockout = kv_get(kv, "lockout", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
        pe.deadband = kv_get(kv, "lockout-db", buf, sizeof buf) ? strtod(buf, NULL) : 0.56;    /* 1 F */
        pe.ignore = kv_get(kv, "ignore", buf, sizeof buf) ? strtod(buf, NULL) : 0;
        pe.min_on_s = kv_get(kv, "min-on-s", buf, sizeof buf) ? strtod(buf, NULL) : 900;
        pe.min_off_s = kv_get(kv, "min-off-s", buf, sizeof buf) ? strtod(buf, NULL) : 900;
        pe.no_request_s = kv_get(kv, "no-request-s", buf, sizeof buf) ? strtod(buf, NULL) : 180;
        if (!nreq || !isfinite(pe.lockout) || !(pe.deadband >= 0) || pe.ignore < 0 || pe.min_on_s < 0 ||
            pe.min_off_s < 0 || pe.no_request_s < 0) {
            fprintf(stderr, "ctrld: %s: mode=plant-enable needs requests=, lockout=, lockout-db >= 0, ignore >= 0, "
                    "min-on-s, min-off-s, no-request-s >= 0\n", loop);
            return 1;
        }
        kv_get(kv, "pump", pump, sizeof pump);
        kv_get(kv, "proof", proofs, sizeof proofs);
        for (char *save = NULL, *p = strtok_r(proofs, ",", &save); p && nproof < MAX_REQ; p = strtok_r(NULL, ",", &save))
            proof_path[nproof++] = p;
        ps.overrun_s = kv_get(kv, "overrun-s", buf, sizeof buf) ? strtod(buf, NULL) : 180;
        if (!pump[0] != !nproof || !(ps.overrun_s >= 0)) {
            fprintf(stderr, "ctrld: %s: plant-enable takes pump= and proof= together, overrun-s >= 0\n", loop);
            return 1;
        }
    }
    if (trm) {
        kv_get(kv, "device", device, sizeof device);
        sp_min = kv_get(kv, "sp-min", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
        tr.trim = kv_get(kv, "trim", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
        tr.respond = kv_get(kv, "respond", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
        tr.respond_max = kv_get(kv, "respond-max", buf, sizeof buf) ? strtod(buf, NULL) : NAN;
        tr.ignore = kv_get(kv, "ignore", buf, sizeof buf) ? strtod(buf, NULL) : 0;
        tr.step_s = kv_get(kv, "step-s", buf, sizeof buf) ? strtod(buf, NULL) : 120;
        tr.delay_s = kv_get(kv, "delay-s", buf, sizeof buf) ? strtod(buf, NULL) : 600;
        if (!nreq || !isfinite(sp_min) || !isfinite(tr.trim) || !isfinite(tr.respond) || !isfinite(tr.respond_max) ||
            !(tr.step_s > 0) || tr.delay_s < 0 || tr.ignore < 0) {
            fprintf(stderr, "ctrld: %s: mode=trim-respond needs requests=, sp-min=, trim=, respond=, respond-max=, "
                    "step-s > 0, delay-s >= 0, ignore >= 0\n", loop);
            return 1;
        }
    }
    if (out_prio < 1 || out_prio > BMS_PRIORITIES || out_prio == 6 || period_ms < 10 || period_ms > 60000) {
        fprintf(stderr, "ctrld: %s: priority must be 1..16 but not 6, period-ms 10..60000\n", loop);
        return 1;
    }
    if (load_points(pconf, loop, target))
        return 1;
    int pv_fd = open_point(measured, O_RDONLY), cmd_fd = open_point(target, O_RDWR);
    if (pv_fd == -1 || cmd_fd == -1)
        return 1;
    int req_fd[MAX_REQ];
    for (int i = 0; i < nreq; i++)
        if ((req_fd[i] = open_point(req_path[i], O_RDONLY)) == -1)
            return 1;
    int dev_fd = -1;
    if (device[0] && (dev_fd = open_point(device, O_RDONLY)) == -1)
        return 1;
    int pump_fd = -1, proof_fd[MAX_REQ];
    if (pump[0] && (pump_fd = open_point(pump, O_RDWR)) == -1)
        return 1;
    for (int i = 0; i < nproof; i++)
        if ((proof_fd[i] = open_point(proof_path[i], O_RDONLY)) == -1)
            return 1;

    /* SIGUSR1 (trace) and SIGTERM/SIGINT (stop) are taken by the trace thread; the timer signal by sigwaitinfo */
    sigset_t tset, cset;
    sigemptyset(&tset);
    sigaddset(&tset, SIGUSR1);
    sigaddset(&tset, SIGTERM);
    sigaddset(&tset, SIGINT);
    sigemptyset(&cset);
    sigaddset(&cset, SIGRTMIN);
    sigset_t all = tset;
    sigaddset(&all, SIGRTMIN);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    if (mlockall(MCL_CURRENT | MCL_FUTURE) && verbose)
        perror("ctrld: mlockall (continuing)");
    pthread_t tt;
    pthread_create(&tt, NULL, trace_thread, &tset);       /* before raising our priority: it stays ordinary */
    if (prio > 0) {
        struct sched_param sp = {.sched_priority = prio};
        int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        if (rc)
            fprintf(stderr, "ctrld: SCHED_FIFO %d: %s\n", prio, strerror(rc));
    }

    struct sigevent ev = {0};
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGRTMIN;
    timer_t tm;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tm)) {
        perror("ctrld: timer_create");
        return 1;
    }
    const char *timer_kind = "tick";
#ifdef __QNX__
    /* a tolerance below the clock period makes it a high-resolution timer (needs high_resolution_timer) */
    struct itimerspec tol = {.it_value = {.tv_sec = 0, .tv_nsec = 1}};
    if (timer_settime(tm, TIMER_TOLERANCE, &tol, NULL) == 0)
        timer_kind = "high-resolution";
    else
        fprintf(stderr, "ctrld: high-resolution timer: %s; using the clock tick\n", strerror(errno));
#else
    timer_kind = "hrtimer";
#endif
    uint64_t period = (uint64_t)period_ms * 1000000ull, first = mono_ns() + 200000000ull;
    struct itimerspec its = {
        .it_value = {.tv_sec = (time_t)(first / 1000000000ull), .tv_nsec = (long)(first % 1000000000ull)},
        .it_interval = {.tv_sec = (time_t)(period / 1000000000ull), .tv_nsec = (long)(period % 1000000000ull)},
    };
    if (timer_settime(tm, TIMER_ABSTIME, &its, NULL)) {
        perror("ctrld: timer_settime");
        return 1;
    }
    if (pen)
        fprintf(stderr, "ctrld: %s: plant enable on %d request point(s) (ignore %g), lockout at %s %g (+%g), "
                "minimum on %g s, off %g s, %g s without requests -> %s at priority %d, every %u ms (%s timer)\n", loop,
                nreq, pe.ignore, measured, pe.lockout, pe.deadband, pe.min_on_s, pe.min_off_s, pe.no_request_s, target,
                out_prio, period_ms, timer_kind);
    if (pen && pump_fd != -1)
        fprintf(stderr, "ctrld: %s: pump %s, heat pump only with flow proven by %d point(s), pump runs on %g s\n", loop,
                pump, nproof, ps.overrun_s);
    else if (trm)
        fprintf(stderr, "ctrld: %s: trim and respond on %d request point(s) (trim %g, respond %g, at most %g, ignore %g, "
                "every %g s after %g s), between %g and the reset of %s (%g -> %g, %g -> %g)%s%s -> %s at priority %d, "
                "every %u ms (%s timer)\n", loop, nreq, tr.trim, tr.respond, tr.respond_max, tr.ignore, tr.step_s,
                tr.delay_s, sp_min, measured, rx1, ry1, rx2, ry2, device[0] ? " while on: " : "", device, target,
                out_prio, period_ms, timer_kind);
    else if (reset)
        fprintf(stderr, "ctrld: %s: reset %s (%g -> %g, %g -> %g) -> %s at priority %d, every %u ms (%s timer), "
                "deadband %g\n", loop, measured, rx1, ry1, rx2, ry2, target, out_prio, period_ms, timer_kind, deadband);
    else
        fprintf(stderr, "ctrld: %s: %s -> %s at priority %d, kp %g ki %g, every %u ms (%s timer), deadband %g\n", loop,
                measured, target, out_prio, kp, ki, period_ms, timer_kind, deadband);

    const double dt = period_ms / 1000.0;
    double integral = 0, last_written = NAN;
    int running = 0, holding = 0;               /* holding: our priority slot has a value */
    int pe_started = 0, ps_started = 0, pump_holding = 0, pump_last = -1, last_proven = -1;
    enum pe_reason last_why = (enum pe_reason)-1;
    static const char *const pe_why[] = {"requests below the lockout", "no requests", "outdoor air above the lockout",
                                         "minimum off time", "minimum on time", "schedule off"};
    uint32_t late_max_cur = 0, late_max_prev = 0, cycles_min = 60000u / period_ms;
    uint64_t expected = first, overruns = 0;
    for (uint32_t k = 0;; k++) {
        siginfo_t si;
        int sig;
        while ((sig = sigwaitinfo(&cset, &si)) == -1 && errno == EINTR)
            ;
        uint64_t t0 = mono_ns();
        int ov = timer_getoverrun(tm);
        if (ov > 0) {
            overruns += (uint64_t)ov;
            expected += (uint64_t)ov * period;
        }
        uint32_t late_us = t0 > expected ? (uint32_t)((t0 - expected) / 1000u) : 0;
        expected += period;
        if (stop)
            break;

        struct bms_command c_sp, c_en;
        struct bms_value pv, cv;
        int have_sp = devctl(own_fd[R_SETPOINT], DCMD_BMS_COMMAND, &c_sp, sizeof c_sp, NULL) == EOK && c_sp.active;
        int en = devctl(own_fd[R_ENABLE], DCMD_BMS_COMMAND, &c_en, sizeof c_en, NULL) == EOK && c_en.active &&
                 c_en.value != 0;
        int pv_ok = devctl(pv_fd, DCMD_BMS_READ, &pv, sizeof pv, NULL) == EOK && pv.quality == BMS_Q_OK;
        int cv_ok = devctl(cmd_fd, DCMD_BMS_READ, &cv, sizeof cv, NULL) == EOK;

        /* the loop's own points: what was commanded is what they read; a reset shows the target it computes */
        push(R_ENABLE, en, BMS_Q_OK);
        double target_v = NAN;
        if (reset) {
            if (pv_ok) {
                double f = (pv.value - rx1) / (rx2 - rx1);
                target_v = ry1 + (ry2 - ry1) * fmin(1.0, fmax(0.0, f));
                target_v = fmin(cmd_max, fmax(cmd_min, target_v));
                if (!trm)
                    push(R_SETPOINT, target_v, BMS_Q_OK);
            } else if (trm) {
                target_v = fmin(cmd_max, fmax(ry1, ry2));     /* outdoor sensor lost: the highest ceiling */
            }
        } else if (have_sp)
            push(R_SETPOINT, c_sp.value, BMS_Q_OK);

        int want = en && (reset || pen || have_sp), overridden = cv_ok && cv.cmd_priority > 0 && cv.cmd_priority < out_prio;
        double u = 0;
        if (want && !running) {
            /* bumpless start from what the commanded point has now */
            integral = cv_ok ? cv.value : 0;
            running = 1;
            if (verbose)
                fprintf(stderr, "ctrld: %s on, setpoint %g, starting from %g\n", loop, c_sp.value, integral);
        } else if (!want && running) {
            running = 0;
            tr.started = 0;
            pe_started = 0;
            if (verbose)
                fprintf(stderr, "ctrld: %s off\n", loop);
        }
        double now_s = (double)mono_ns() / 1e9, r = 0;
        int hp_want = 0;
        if ((trm || pen) && running)
            for (int i = 0; i < nreq; i++) {
                struct bms_value rv;
                if (devctl(req_fd[i], DCMD_BMS_READ, &rv, sizeof rv, NULL) == EOK && rv.quality == BMS_Q_OK)
                    r += rv.value;
            }
        if (trm && running) {
            /* trim and respond below the reset line: target_v is the ceiling here, the requests drive the rest;
               while overridden it holds (the loads' requests then answer the operator's water, not ours). With a
               device, it runs only while the device is on and starts from the ceiling (SP0) each time it comes on */
            int dev_on = 1;
            if (dev_fd != -1) {
                struct bms_value dv;
                dev_on = devctl(dev_fd, DCMD_BMS_READ, &dv, sizeof dv, NULL) == EOK && dv.quality == BMS_Q_OK &&
                         dv.value != 0;
            }
            if (!dev_on) {
                if (tr.started && verbose)
                    fprintf(stderr, "ctrld: %s: %s is off, back to %g\n", loop, device, target_v);
                tr.started = 0;
            } else {
                if (!tr.started)
                    tr_start(&tr, target_v, now_s);
                if (overridden)
                    tr.t_next = now_s + tr.step_s;
                int stepped = tr_update(&tr, r, fmax(cmd_min, sp_min), target_v, now_s);
                if (stepped && verbose)
                    fprintf(stderr, "ctrld: %s: %g requests -> %g (ceiling %g)\n", loop, r, tr.sp, target_v);
                target_v = tr.sp;
            }
            push(R_SETPOINT, target_v, BMS_Q_OK);
        }
        if (pen && running) {
            /* Guideline 36 plant enable: the decision goes to our slot whether or not a higher priority overrides
               it, so the plant does what the sequence says the moment the override is released */
            if (!pe_started) {
                pe_init(&pe, cv_ok && cv.value != 0, now_s);
                pe_started = 1;
            }
            enum pe_reason why;
            pe_update(&pe, r, pv_ok ? pv.value : NAN, 1, now_s, &why);
            if (why != last_why)
                fprintf(stderr, "ctrld: %s: plant %s (%s; outdoor %g, lockout %g, %g requests)\n", loop,
                        pe.on ? "enabled" : "disabled", pe_why[why], pv_ok ? pv.value : NAN, pe.lockout, r);
            last_why = why;
            push(R_SETPOINT, pe.lockout, BMS_Q_OK);
            hp_want = pe.on;
            if (pump_fd != -1) {
                /* the plant's pump, and the heat pump only with flow proven (all proof points ok and on) */
                int proven = 1;
                for (int i = 0; i < nproof; i++) {
                    struct bms_value fv;
                    proven &= devctl(proof_fd[i], DCMD_BMS_READ, &fv, sizeof fv, NULL) == EOK &&
                              fv.quality == BMS_Q_OK && fv.value != 0;
                }
                int hp_now = cv_ok && cv.value != 0, pump_want;
                if (!ps_started) {
                    ps_init(&ps, hp_now);
                    ps_started = 1;
                }
                ps_update(&ps, pe.on, proven, hp_now, now_s, &pump_want, &hp_want);
                if (pe.on && proven != last_proven)
                    fprintf(stderr, "ctrld: %s: flow %s\n", loop,
                            proven ? "proven: heat pump enabled" : "not proven: heat pump held off, pump on");
                last_proven = pe.on ? proven : -1;
                if (!pump_holding || pump_want != pump_last) {
                    if (command(pump_fd, pump, pump_want, out_prio, 0) == 0) {
                        pump_last = pump_want;
                        pump_holding = 1;
                    }
                }
            }
        } else if (pump_holding) {
            /* the loop is off (schedule off): the heat pump's slot is handed back below; the pump keeps running
               while the heat pump still runs (another writer holds it on) and for overrun-s after it stops, then
               its slot is handed back too */
            int hp_now = cv_ok && cv.value != 0, pump_want, hp_unused;
            ps_update(&ps, 0, 0, hp_now, now_s, &pump_want, &hp_unused);
            if (pump_want) {
                if (pump_last != 1 && command(pump_fd, pump, 1, out_prio, 0) == 0)
                    pump_last = 1;
            } else if (command(pump_fd, pump, 0, out_prio, 1) == 0) {
                pump_holding = 0;
                pump_last = -1;
                ps_started = 0;
                if (verbose)
                    fprintf(stderr, "ctrld: %s: pump run-on over, %s handed back\n", loop, pump);
            }
        }
        if (running) {
            if (pen) {
                u = hp_want;
                if (!holding || isnan(last_written) || u != last_written) {
                    if (command(cmd_fd, target, u, out_prio, 0) == 0) {
                        last_written = u;
                        holding = 1;
                    }
                }
            } else if (overridden && reset && pv_ok) {
                /* a reset keeps its own target in its slot while overridden: that is what the point goes back to
                   when the override is relinquished (a PI loop tracks the winner instead, below, for a bumpless
                   return; a reset has no state to wind up) */
                u = target_v;
                if (!holding || isnan(last_written) || fabs(u - last_written) >= deadband) {
                    if (command(cmd_fd, target, u, out_prio, 0) == 0) {
                        last_written = u;
                        holding = 1;
                    }
                }
            } else if (overridden) {
                /* track the winner, and keep our own slot at its value: when the override is relinquished, the
                   priority array falls back to our slot, so the drive does not jump to an old loop output */
                integral = cv.cmd_value;
                u = integral;
                if (!holding || isnan(last_written) || fabs(u - last_written) >= deadband) {
                    if (command(cmd_fd, target, u, out_prio, 0) == 0) {
                        last_written = u;
                        holding = 1;
                    }
                }
            } else if (!pv_ok) {
                u = isnan(last_written) ? integral : last_written;     /* bad measurement: hold */
            } else if (reset) {
                u = target_v;
                if (!holding || isnan(last_written) || fabs(u - last_written) >= deadband) {
                    if (command(cmd_fd, target, u, out_prio, 0) == 0) {
                        last_written = u;
                        holding = 1;
                    }
                }
            } else {
                double e = c_sp.value - pv.value, i_next = integral + ki * e * dt;
                u = kp * e + i_next;
                /* anti-windup: while the output is at a limit, do not integrate further into it */
                if (!((u > cmd_max && e > 0) || (u < cmd_min && e < 0)))
                    integral = fmin(cmd_max, fmax(cmd_min, i_next));
                u = fmin(cmd_max, fmax(cmd_min, u));
                if (!holding || isnan(last_written) || fabs(u - last_written) >= deadband) {
                    if (command(cmd_fd, target, u, out_prio, 0) == 0) {
                        last_written = u;
                        holding = 1;
                    }
                }
            }
        } else if (holding) {
            if (command(cmd_fd, target, 0, out_prio, 1) == 0) {
                holding = 0;
                last_written = NAN;
            }
        }
        /* a plant enable shows whether the plant is enabled (the heat pump may still wait for proof of flow) */
        push(R_OUTPUT, running ? (pen ? pe.on : u) : 0, BMS_Q_OK);

        if (late_us > late_max_cur)
            late_max_cur = late_us;
        if (k % cycles_min == cycles_min - 1) {
            if (verbose)
                fprintf(stderr, "ctrld: start latency, worst of the last minute: %u us (overruns %llu)\n",
                        late_max_cur, (unsigned long long)overruns);
            late_max_prev = late_max_cur;
            late_max_cur = 0;
        }
        push(R_LATENCY, late_max_cur > late_max_prev ? late_max_cur : late_max_prev, BMS_Q_OK);

        struct timespec rt;
        clock_gettime(CLOCK_REALTIME, &rt);
        struct cycle *cy = &trace[trace_n % TRACE_N];
        cy->t_ms = (int64_t)rt.tv_sec * 1000 + rt.tv_nsec / 1000000;
        cy->sp = have_sp ? (float)c_sp.value : NAN;
        cy->pv = pv_ok ? (float)pv.value : NAN;
        cy->u = (float)(running ? u : 0);
        cy->prio = (int8_t)(cv_ok ? cv.cmd_priority : -1);
        cy->run = (int8_t)running;
        cy->late_us = late_us;
        cy->busy_us = (uint32_t)((mono_ns() - t0) / 1000u);
        trace_n++;
        (void)sig;
    }
    if (holding)
        command(cmd_fd, target, 0, out_prio, 1);        /* stopped on purpose: hand the drive back */
    if (pump_holding)
        command(pump_fd, pump, 0, out_prio, 1);
    fprintf(stderr, "ctrld: %s stopped\n", loop);
    return 0;

usage:
    fprintf(stderr, "usage: ctrld -c points.conf -k connections.conf -n <loop> [-P priority] [-o trace.csv] [-v]\n");
    return 2;
}
