/*
 * rtjitter - how late a periodic real-time thread wakes up, for checking a board before running control loops on it.
 * The same source builds on QNX 8.0 and on Linux.
 *
 *   rtjitter measure [-p prio] [-i period_us] [-n count] [-T] [-o file] [-C temp_c] [-B]
 *       a SCHED_FIFO thread at <prio> (default 80 on Linux, 30 on QNX) waits for a periodic POSIX timer
 *       (CLOCK_MONOTONIC, every <period_us>, default 1000) <count> times (default 60000) and records how long after
 *       each expiry it ran. Prints one summary line (microseconds): min, median, p99, p99.9, p99.99, max, and how
 *       many expiries were missed (timer overruns). -o also writes every sample (ns, one per line).
 *       On QNX the timer is a high-resolution one (a tolerance below the clock period, so it is not aligned to the
 *       1 ms tick; needs the PROCMGR_AID_HIGH_RESOLUTION_TIMER ability, e.g. run as root); -T uses the default
 *       tick-based timer instead, to show the difference. Linux uses its hrtimers either way.
 *
 *       Board state (Raspberry Pi): while measuring, a thread at ordinary priority reads the SoC temperature, the
 *       measured ARM clock and the firmware's throttle flags once a second with vcgencmd (present on Raspberry Pi
 *       OS and on QNX 8.0 for the Pi 4). A "board:" line gives the temperature range, the clock range, the flags
 *       seen, and for how many seconds the board was degraded: under-voltage, frequency capped, throttled or at
 *       the soft temperature limit at that moment (get_throttled bits 0-3). If it was, a "while degraded:" line
 *       gives the latency of just the samples taken in those seconds (the state read at one second is applied
 *       until the next reading), so a passively cooled board that throttles still gives a result, and says so.
 *       The firmware's capping is not visible to Linux cpufreq, hence vcgencmd.
 *       -o also writes <file>.board: ms since the first expiry, degrees C, ARM clock in Hz, flags.
 *       -C waits until the SoC is below <temp_c> before starting, so runs start from the same temperature.
 *       -B leaves the board thread out (to check that it does not disturb the measurement).
 *   rtjitter hog [-c threads] [-t seconds]
 *       busy-loops <threads> ordinary (SCHED_OTHER) threads, default one per CPU, for <seconds> (default 60).
 *   rtjitter disk [-t seconds] -f file
 *       writes 1 MiB to <file> and fsync()s it, over and over, for <seconds>; removes the file at the end.
 *
 * Memory is locked (mlockall) for the measurement, as a real-time task would do.
 * SPDX-License-Identifier: Apache-2.0
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#define DEFAULT_PRIO 30
#else
#define DEFAULT_PRIO 80
#endif

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static double pct(const uint32_t *s, size_t n, double p)
{
    size_t i = (size_t)(p / 100.0 * (double)(n - 1) + 0.5);
    return s[i] / 1000.0;
}

/* ---- board state: Raspberry Pi firmware, read through vcgencmd ---- */

extern char **environ;
static const char *vc_path;

/* Runs "vcgencmd <arg> [<arg2>]" and returns the number after '=' ("temp=50.1'C", "frequency(48)=1500345728",
   "throttled=0x50000"). posix_spawn, not fork: a fork of this process, whose memory is locked, would make the
   real-time thread take copy-on-write faults that would show up as latency. */
static int vc_query(const char *arg, const char *arg2, double *val)
{
    int fd[2];
    if (pipe(fd))
        return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fd[1], 1);
    posix_spawn_file_actions_addclose(&fa, fd[0]);
    posix_spawn_file_actions_addclose(&fa, fd[1]);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK);
    char *argv[] = {(char *)vc_path, (char *)arg, (char *)arg2, NULL};
    pid_t pid;
    int rc = posix_spawn(&pid, vc_path, &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(fd[1]);
    char buf[128];
    size_t n = 0;
    ssize_t r;
    if (!rc)
        while (n < sizeof buf - 1 && (r = read(fd[0], buf + n, sizeof buf - 1 - n)) > 0)
            n += (size_t)r;
    close(fd[0]);
    if (rc)
        return -1;
    int st;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st))
        return -1;
    buf[n] = 0;
    char *eq = strchr(buf, '=');
    if (!eq)
        return -1;
    *val = strncmp(eq + 1, "0x", 2) ? strtod(eq + 1, NULL) : (double)strtoul(eq + 1, NULL, 16);
    return 0;
}

static int vc_find(void)
{
    static const char *const paths[] = {"/usr/bin/vcgencmd", "/system/bin/vcgencmd", "/opt/vc/bin/vcgencmd"};
    double t;
    for (size_t i = 0; i < sizeof paths / sizeof *paths; i++) {
        vc_path = paths[i];
        if (access(vc_path, X_OK) == 0 && vc_query("measure_temp", NULL, &t) == 0)
            return 0;
    }
    vc_path = NULL;
    return -1;
}

struct board {
    uint32_t t_ms;     /* since the first timer expiry */
    float temp_c;
    uint32_t clock_hz; /* measured ARM clock */
    uint32_t flags;    /* get_throttled */
};
#define DEGRADED 0xfu  /* now: under-voltage, frequency capped, throttled, soft temperature limit */

static struct board *bd;
static size_t bd_n, bd_cap;
static uint64_t bd_first;
static volatile int bd_stop;

static int board_read(struct board *b)
{
    double temp, clk, fl;
    if (vc_query("measure_temp", NULL, &temp) || vc_query("measure_clock", "arm", &clk) ||
        vc_query("get_throttled", NULL, &fl))
        return -1;
    b->temp_c = (float)temp;
    b->clock_hz = (uint32_t)clk;
    b->flags = (uint32_t)fl;
    return 0;
}

static void *board_thread(void *arg)
{
    (void)arg;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (!bd_stop && bd_n < bd_cap) {
        struct board b;
        uint64_t t = now_ns();
        if (board_read(&b) == 0) {
            b.t_ms = t > bd_first ? (uint32_t)((t - bd_first) / 1000000u) : 0;
            bd[bd_n++] = b;
        }
        next.tv_sec++;
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
            ;
    }
    return NULL;
}

static void summary(const char *what, uint32_t *s, size_t n)
{
    qsort(s, n, sizeof *s, cmp_u32);
    printf("%s n=%zu | us: min %.1f median %.1f p99 %.1f p99.9 %.1f p99.99 %.1f max %.1f\n", what, n, s[0] / 1000.0,
           pct(s, n, 50), pct(s, n, 99), pct(s, n, 99.9), pct(s, n, 99.99), s[n - 1] / 1000.0);
}

/* ---- measurement ---- */

static int measure(int prio, unsigned period_us, size_t count, int tick_mode, const char *out, double cool_c,
                   int no_board)
{
    uint32_t *lat = calloc(count, sizeof *lat), *at_ms = calloc(count, sizeof *at_ms);
    if (!lat || !at_ms) {
        perror("rtjitter: calloc");
        return 1;
    }
    int board = !no_board && vc_find() == 0;
    if (!no_board && !board)
        fprintf(stderr, "rtjitter: vcgencmd not found or not working, board state not recorded\n");
    if (board && cool_c > 0) {
        struct board b;
        for (int waited = 0; board_read(&b) == 0 && b.temp_c >= cool_c; waited += 2) {
            if (waited % 30 == 0)
                fprintf(stderr, "rtjitter: SoC at %.1f C, waiting for < %.1f C\n", b.temp_c, cool_c);
            sleep(2);
        }
    }
    if (board) {
        bd_cap = (size_t)((uint64_t)count * period_us / 1000000u) + 30;
        bd = calloc(bd_cap, sizeof *bd);
        if (!bd)
            board = 0;
    }
    if (mlockall(MCL_CURRENT | MCL_FUTURE))
        perror("rtjitter: mlockall (continuing)");
    /* the timer signal is taken with sigwaitinfo(), never by a handler; blocked before the board thread starts so
       that thread inherits the mask and never takes the signal */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    uint64_t period = (uint64_t)period_us * 1000u, first = now_ns() + 100000000ull;   /* start in 100 ms */
    bd_first = first;
    pthread_t bt;
    if (board && pthread_create(&bt, NULL, board_thread, NULL))   /* created before SCHED_FIFO: ordinary priority */
        board = 0;
    struct sched_param sp = {.sched_priority = prio};
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc) {
        fprintf(stderr, "rtjitter: SCHED_FIFO %d: %s\n", prio, strerror(rc));
        return 1;
    }
    struct sigevent ev = {0};
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGRTMIN;
    timer_t tm;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tm)) {
        perror("rtjitter: timer_create");
        return 1;
    }
    struct itimerspec its = {
        .it_value = {.tv_sec = (time_t)(first / 1000000000ull), .tv_nsec = (long)(first % 1000000000ull)},
        .it_interval = {.tv_sec = (time_t)(period / 1000000000ull), .tv_nsec = (long)(period % 1000000000ull)},
    };
#ifdef __QNX__
    /* QNX 8.0: a tolerance below the clock period, set before arming, makes this a high-resolution timer whose
       expiry programs the timer hardware instead of waiting for the next tick (Programmer's Guide, "High-resolution
       timers"; needs the PROCMGR_AID_HIGH_RESOLUTION_TIMER ability). TIMER_PRECISE has no effect in 8.0. */
    if (!tick_mode) {
        struct itimerspec tol = {.it_value = {.tv_sec = 0, .tv_nsec = 1}};
        if (timer_settime(tm, TIMER_TOLERANCE, &tol, NULL)) {
            perror("rtjitter: high-resolution timer (TIMER_TOLERANCE)");
            return 1;
        }
    }
#else
    (void)tick_mode;
#endif
    if (timer_settime(tm, TIMER_ABSTIME, &its, NULL)) {
        perror("rtjitter: timer_settime");
        return 1;
    }
    long overruns = 0;
    for (size_t k = 0; k < count; k++) {
        siginfo_t si;
        while (sigwaitinfo(&set, &si) == -1 && errno == EINTR)
            ;
        uint64_t t = now_ns(), expected = first + (k + (uint64_t)overruns) * period;
        int ov = timer_getoverrun(tm);
        if (ov > 0) {
            overruns += ov;
            expected += (uint64_t)ov * period;
        }
        lat[k] = t > expected ? (uint32_t)(t - expected > UINT32_MAX ? UINT32_MAX : t - expected) : 0;
        at_ms[k] = (uint32_t)((expected - first) / 1000000u);
    }
    timer_delete(tm);
    if (board) {
        bd_stop = 1;
        pthread_join(bt, NULL);
    }
    if (out) {
        FILE *f = fopen(out, "w");
        if (f) {
            for (size_t k = 0; k < count; k++)
                fprintf(f, "%u\n", lat[k]);
            fclose(f);
        } else {
            perror(out);
        }
        if (board) {
            char name[4096];
            snprintf(name, sizeof name, "%s.board", out);
            f = fopen(name, "w");
            if (f) {
                for (size_t i = 0; i < bd_n; i++)
                    fprintf(f, "%u %.1f %u 0x%x\n", bd[i].t_ms, bd[i].temp_c, bd[i].clock_hz, bd[i].flags);
                fclose(f);
            } else {
                perror(name);
            }
        }
    }
    /* samples taken while the board was degraded; before the first reading the state is unknown and not counted */
    uint32_t *deg = NULL;
    size_t ndeg = 0;
    if (board && bd_n && (deg = malloc(count * sizeof *deg))) {
        size_t i = 0;
        for (size_t k = 0; k < count; k++) {
            while (i + 1 < bd_n && bd[i + 1].t_ms <= at_ms[k])
                i++;
            if (bd[i].t_ms <= at_ms[k] && (bd[i].flags & DEGRADED))
                deg[ndeg++] = lat[k];
        }
    }
    qsort(lat, count, sizeof *lat, cmp_u32);
    struct utsname u;
    uname(&u);
    printf("%s %s %s prio=%d period=%uus n=%zu timer=%s | us: min %.1f median %.1f p99 %.1f p99.9 %.1f p99.99 %.1f "
           "max %.1f | missed %ld\n",
           u.sysname, u.release, u.machine, prio, period_us, count,
#ifdef __QNX__
           tick_mode ? "tick" : "hires",
#else
           "hrtimer",
#endif
           lat[0] / 1000.0, pct(lat, count, 50), pct(lat, count, 99), pct(lat, count, 99.9), pct(lat, count, 99.99),
           lat[count - 1] / 1000.0, overruns);
    if (board && bd_n) {
        float tmax = bd[0].temp_c;
        uint32_t cmin = bd[0].clock_hz, cmax = bd[0].clock_hz, seen = 0;
        size_t sdeg = 0, suv = 0;
        for (size_t i = 0; i < bd_n; i++) {
            if (bd[i].temp_c > tmax)
                tmax = bd[i].temp_c;
            if (bd[i].clock_hz < cmin)
                cmin = bd[i].clock_hz;
            if (bd[i].clock_hz > cmax)
                cmax = bd[i].clock_hz;
            seen |= bd[i].flags;
            sdeg += (bd[i].flags & DEGRADED) != 0;
            suv += (bd[i].flags & 1u) != 0;
        }
        printf("board: temp %.1f..%.1f C, arm clock %u..%u MHz, throttled flags seen 0x%x, degraded %zu of %zu s "
               "(under-voltage %zu s), samples while degraded %zu\n",
               bd[0].temp_c, tmax, (cmin + 500000u) / 1000000u, (cmax + 500000u) / 1000000u, seen, sdeg, bd_n, suv,
               ndeg);
        if (ndeg)
            summary("while degraded:", deg, ndeg);
    } else if (!no_board) {
        printf("board: not recorded\n");
    }
    free(deg);
    free(bd);
    free(at_ms);
    free(lat);
    return 0;
}

static volatile int stop_flag;

static void *spin(void *arg)
{
    (void)arg;
    volatile uint64_t x = 0;
    while (!stop_flag)
        x++;
    return NULL;
}

static int hog(int threads, int seconds)
{
    if (threads <= 0)
        threads = (int)sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t t[64];
    if (threads > 64)
        threads = 64;
    for (int i = 0; i < threads; i++)
        pthread_create(&t[i], NULL, spin, NULL);
    sleep((unsigned)seconds);
    stop_flag = 1;
    for (int i = 0; i < threads; i++)
        pthread_join(t[i], NULL);
    printf("hog: %d threads for %d s\n", threads, seconds);
    return 0;
}

static int disk(int seconds, const char *file)
{
    static char buf[1 << 20];
    memset(buf, 0xa5, sizeof buf);
    uint64_t end = now_ns() + (uint64_t)seconds * 1000000000ull;
    int n = 0;
    while (now_ns() < end) {
        int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd == -1) {
            perror(file);
            return 1;
        }
        if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf)
            perror("rtjitter: write");
        fsync(fd);
        close(fd);
        n++;
    }
    unlink(file);
    printf("disk: %d x 1 MiB written and synced in %d s\n", n, seconds);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        goto usage;
    const char *cmd = argv[1];
    int prio = DEFAULT_PRIO, tick_mode = 0, no_board = 0, threads = 0, seconds = 60, opt;
    unsigned period_us = 1000;
    size_t count = 60000;
    double cool_c = 0;
    const char *out = NULL, *file = NULL;
    optind = 2;
    while ((opt = getopt(argc, argv, "p:i:n:To:C:Bc:t:f:")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'i': period_us = (unsigned)strtoul(optarg, NULL, 10); break;
        case 'n': count = strtoul(optarg, NULL, 10); break;
        case 'T': tick_mode = 1; break;
        case 'o': out = optarg; break;
        case 'C': cool_c = strtod(optarg, NULL); break;
        case 'B': no_board = 1; break;
        case 'c': threads = atoi(optarg); break;
        case 't': seconds = atoi(optarg); break;
        case 'f': file = optarg; break;
        default: goto usage;
        }
    }
    if (!strcmp(cmd, "measure") && count > 0 && period_us > 0)
        return measure(prio, period_us, count, tick_mode, out, cool_c, no_board);
    if (!strcmp(cmd, "hog"))
        return hog(threads, seconds);
    if (!strcmp(cmd, "disk") && file)
        return disk(seconds, file);
usage:
    fprintf(stderr, "usage: rtjitter measure [-p prio] [-i period_us] [-n count] [-T] [-o file] [-C temp_c] [-B]\n"
                    "       rtjitter hog [-c threads] [-t seconds]\n"
                    "       rtjitter disk [-t seconds] -f file\n");
    return 2;
}
