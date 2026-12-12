/*
 * bmslat - how long a client waits for bmsd (M3 real-time test).
 *
 *   bmslat measure [-p prio] [-n count] [-i interval_us] <path>
 *       time DCMD_BMS_READ (one message, as the protocol clients send) on <path> at FIFO <prio>
 *       (default 30, the RTU client's priority); prints min, median, p99, p99.9 and max in microseconds
 *   bmslat load [-p prio] [-i interval_us] [-t seconds] -w <text> <path>
 *       write <text> to <path> at round-robin <prio> (default 10, below every gateway client) until
 *       <seconds> pass; every write makes bmsd save its state file with fsync(), its slowest request.
 *       "null@14" on a point where nobody uses priority 14 changes no command. Each write is an
 *       audit line in bmsd's slog2 buffer.
 *   bmslat hog [-p prio] [-t seconds] [-c threads] [-b burst_ms -g gap_ms]
 *       busy-loop <threads> threads (default: one per CPU) at FIFO <prio> (default 20) for <seconds>,
 *       or in bursts of <burst_ms> with <gap_ms> pauses: everything below <prio> gets no CPU during a
 *       burst. This shows whether bmsd, while serving the load client, runs at the load client's
 *       priority (and so is starved) or at the waiting client's.
 *
 * <path> is relative to /dev/bms, e.g. pump-1/speed.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "bms.h"

static double cycles_per_us;

static int set_prio(int policy, int prio)
{
    struct sched_param sp = {.sched_priority = prio};
    int rc = pthread_setschedparam(pthread_self(), policy, &sp);
    if (rc != EOK)
        fprintf(stderr, "bmslat: priority %d: %s\n", prio, strerror(rc));
    return rc;
}

static int open_point(const char *rel, int flags)
{
    char path[160];
    snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, rel);
    int fd = open(path, flags);
    if (fd == -1)
        fprintf(stderr, "bmslat: %s: %s\n", path, strerror(errno));
    return fd;
}

static void sleep_us(long us)
{
    struct timespec ts = {.tv_sec = us / 1000000, .tv_nsec = (us % 1000000) * 1000};
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR)
        ;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static double us_at(const uint64_t *s, int n, double q)
{
    int i = (int)(q * (n - 1) + 0.5);
    return s[i] / cycles_per_us;
}

static int measure(int prio, int count, long interval_us, const char *rel)
{
    int fd = open_point(rel, O_RDONLY);
    if (fd == -1 || set_prio(SCHED_FIFO, prio) != EOK)
        return 1;
    uint64_t *s = malloc(sizeof *s * (size_t)count);
    if (!s)
        return 1;
    int n = 0, errors = 0;
    for (int i = 0; i < count; i++) {
        struct bms_value v;
        uint64_t t0 = ClockCycles();
        int rc = devctl(fd, DCMD_BMS_READ, &v, sizeof v, NULL);
        uint64_t t1 = ClockCycles();
        if (rc == EOK)
            s[n++] = t1 - t0;
        else
            errors++;
        if (interval_us > 0)
            sleep_us(interval_us);
    }
    if (n == 0) {
        fprintf(stderr, "bmslat: no successful reads (%d errors)\n", errors);
        return 1;
    }
    qsort(s, (size_t)n, sizeof *s, cmp_u64);
    printf("measure %s prio %df: n=%d errors=%d min=%.1f p50=%.1f p99=%.1f p99.9=%.1f max=%.1f us\n", rel, prio, n,
           errors, us_at(s, n, 0), us_at(s, n, 0.5), us_at(s, n, 0.99), us_at(s, n, 0.999), us_at(s, n, 1));
    free(s);
    return 0;
}

static int load(int prio, long interval_us, int seconds, const char *text, const char *rel)
{
    int fd = open_point(rel, O_WRONLY);
    if (fd == -1 || set_prio(SCHED_RR, prio) != EOK)
        return 1;
    size_t len = strlen(text);
    uint64_t end = ClockCycles() + (uint64_t)(seconds * 1e6 * cycles_per_us), longest = 0, total = 0;
    long n = 0, errors = 0;
    while (ClockCycles() < end) {
        uint64_t t0 = ClockCycles();
        if (write(fd, text, len) != (ssize_t)len)
            errors++;
        uint64_t d = ClockCycles() - t0;
        total += d;
        if (d > longest)
            longest = d;
        n++;
        if (interval_us > 0)
            sleep_us(interval_us);
    }
    printf("load %s \"%s\" prio %dr: writes=%ld errors=%ld mean=%.1f max=%.1f us\n", rel, text, prio, n, errors,
           n ? total / cycles_per_us / n : 0, longest / cycles_per_us);
    return 0;
}

static uint64_t hog_end, hog_on;
static long hog_gap_us;

static void *hog_thread(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t now = ClockCycles(), stop = hog_on && now + hog_on < hog_end ? now + hog_on : hog_end;
        while (ClockCycles() < stop)
            ;
        if (stop >= hog_end)
            break;
        sleep_us(hog_gap_us);
    }
    return NULL;
}

static int hog(int prio, int seconds, int threads, long on_ms, long gap_ms)
{
    if (threads <= 0)
        threads = _syspage_ptr->num_cpu;
    if (threads > 64)
        threads = 64;
    hog_on = on_ms > 0 && gap_ms > 0 ? (uint64_t)(on_ms * 1e3 * cycles_per_us) : 0;
    hog_gap_us = gap_ms * 1000;
    hog_end = ClockCycles() + (uint64_t)(seconds * 1e6 * cycles_per_us);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    struct sched_param sp = {.sched_priority = prio};
    pthread_attr_setschedparam(&a, &sp);
    pthread_t t[64];
    int started = 0;
    for (int i = 0; i < threads; i++) {
        int rc = pthread_create(&t[i], &a, hog_thread, NULL);
        if (rc != EOK) {
            fprintf(stderr, "bmslat: hog thread: %s\n", strerror(rc));
            break;
        }
        started++;
    }
    for (int i = 0; i < started; i++)
        pthread_join(t[i], NULL);
    if (hog_on)
        printf("hog prio %df: %d threads for %d s, bursts of %ld ms every %ld ms\n", prio, started, seconds, on_ms,
               on_ms + gap_ms);
    else
        printf("hog prio %df: %d threads for %d s\n", prio, started, seconds);
    return started ? 0 : 1;
}

static void usage(void)
{
    fprintf(stderr, "usage: bmslat measure [-p prio] [-n count] [-i interval_us] <path>\n"
                    "       bmslat load [-p prio] [-i interval_us] [-t seconds] -w <text> <path>\n"
                    "       bmslat hog [-p prio] [-t seconds] [-c threads] [-b burst_ms -g gap_ms]\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 2;
    }
    const char *mode = argv[1];
    int is_measure = !strcmp(mode, "measure"), is_load = !strcmp(mode, "load"), is_hog = !strcmp(mode, "hog");
    if (!is_measure && !is_load && !is_hog) {
        usage();
        return 2;
    }
    int prio = is_measure ? 30 : is_load ? 10 : 20, count = 10000, seconds = 10, threads = 0, c;
    long interval_us = is_measure ? 1000 : 2000, on_ms = 0, gap_ms = 0;
    const char *text = NULL;
    optind = 2;
    while ((c = getopt(argc, argv, "p:n:i:t:w:c:b:g:")) != -1) {
        switch (c) {
        case 'p': prio = atoi(optarg); break;
        case 'n': count = atoi(optarg); break;
        case 'i': interval_us = atol(optarg); break;
        case 't': seconds = atoi(optarg); break;
        case 'w': text = optarg; break;
        case 'c': threads = atoi(optarg); break;
        case 'b': on_ms = atol(optarg); break;
        case 'g': gap_ms = atol(optarg); break;
        default: usage(); return 2;
        }
    }
    if (prio < 1 || prio > 63 || count < 1 || seconds < 1 || seconds > 600) {
        usage();
        return 2;
    }
    cycles_per_us = SYSPAGE_ENTRY(qtime)->cycles_per_sec / 1e6;
    if (is_hog)
        return hog(prio, seconds, threads, on_ms, gap_ms);
    if (optind != argc - 1 || (is_load && !text)) {
        usage();
        return 2;
    }
    return is_measure ? measure(prio, count, interval_us, argv[optind]) : load(prio, interval_us, seconds, text, argv[optind]);
}
