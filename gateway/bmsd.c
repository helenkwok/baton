/*
 * bmsd - QNX resource manager that serves building-automation points as /dev/bms/<equipment>/<point>.
 *
 * Points come from points.conf (generated from the ISO 16484-5 Annex Z point file by tools/pointgen).
 * Protocol clients (modbusd, bacnetd) push field values and fetch commands with devctl() over
 * QNX message passing; mqttd pushes values fed over MQTT with the source's own time (DCMD_BMS_UPDATE_AT).
 * People and other programs use read()/write() on the paths:
 *
 *   $ cat /dev/bms/ahu-1/supply-air-temp
 *   15.19 degrees-celsius ok 2026-11-07T09:42:44Z
 *   $ echo 16.0 > /dev/bms/ahu-1/supply-air-temp-setpoint        (priority 8)
 *   $ echo null@8 > /dev/bms/ahu-1/supply-air-temp-setpoint      (relinquish)
 *
 * Writable points keep a 16-level priority array (BACnet style, ISO 16484-5 Annex H.2 write cache).
 * Read-only points have mode 0444, writable points 0664 (group from -g), so the usual QNX
 * permission checks decide who may command what. Every accepted write is logged to slog2 with
 * the writer's pid and uid.
 *
 * usage: bmsd -c points.conf [-g gid] [-s state-file] [-u client-uid] [-L review-s [-M priorities] [-A file]] [-v]
 *   -L gives overrides at the reviewed priorities (-M "8", "7,8" or "3-8"; default 8, the manual operator) a
 *      review-by time: not rewritten (renewed) within review-s seconds, the override is OVERDUE. bmsd keeps it,
 *      logs a warning naming who holds it and repeats the warning every review-s seconds until it is renewed or
 *      released: a forgotten override is escalated, never silently dropped (a pump may be held off for a reason).
 *   -A names a file of point paths (one per line, from pointgen) whose overdue overrides bmsd releases itself,
 *      for points where handing back to automatic control is always safe.
 *   -s keeps every command (priority array) in a file so it survives a restart.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/* typed handler tables: the OCB is the standard iofunc OCB, the handle our point's attr */
struct _iofunc_ocb;
struct _iofunc_attr;
#define RESMGR_OCB_T struct _iofunc_ocb
#define IOFUNC_OCB_T struct _iofunc_ocb
#define RESMGR_HANDLE_T struct _iofunc_attr

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>
#include <sys/stat.h>

#include "bms.h"

#define MAX_POINTS 256

struct point {
    iofunc_attr_t attr;                 /* must be first: the resource manager hands us &attr */
    struct bms_info info;
    double value;
    int quality;
    struct timespec ts;                 /* CLOCK_REALTIME of the last update */
    uint64_t mono_ns;                   /* CLOCK_MONOTONIC of the last update, for staleness */
    int source_time;                    /* ts came from the source (DCMD_BMS_UPDATE_AT): staleness follows it */
    double pa[BMS_PRIORITIES];
    uint32_t pa_set;                    /* bit i set: slot i+1 holds a value */
    char pa_origin[BMS_PRIORITIES][BMS_ORIGIN_LEN];     /* who wrote each slot, as the writer named itself */
    int32_t pa_pid[BMS_PRIORITIES];     /* and its process id (-1: loaded from the state file) */
    int64_t pa_ts[BMS_PRIORITIES];      /* and when (UTC seconds) */
    uint32_t cmd_seq;
    uint32_t update_seq;                /* increments on every value update (DCMD_BMS_READ) */
    int calc_op;                        /* calculated points: '+', '-', '*', '/' */
    int calc_a, calc_b;                 /* indexes of the operands */
    int auto_release;                   /* -A: an overdue override here is released, not only escalated */
    int64_t overdue_ts[BMS_PRIORITIES]; /* write time of the override last reported overdue (0: not reported) */
    int64_t overdue_log[BMS_PRIORITIES];/* and when it was last reported */
};

static struct point points[MAX_POINTS];
static int npoints;
static slog2_buffer_t logbuf;
static int have_slog;
static uid_t client_uid;
static int verbose;
static const char *state_file;          /* -s: commands survive a restart (Annex H.2 write cache) */
static int lease_s;                     /* -L: seconds until an override at a reviewed priority is due; 0 off */
static uint32_t lease_mask = 1u << 7;   /* -M: the reviewed priorities (bit i: priority i+1); default 8 */
static const char *release_file;        /* -A: points whose overdue overrides bmsd releases itself */

/* when the override in a slot is due for review: its write time plus -L, for reviewed priorities only */
static int64_t slot_expiry(const struct point *p, int s)
{
    if (!lease_s || !(lease_mask & (1u << s)) || !(p->pa_set & (1u << s)) || !p->pa_ts[s])
        return 0;
    return p->pa_ts[s] + lease_s;
}

/*
 * The state file is written by a separate thread at SAVE_PRIORITY, below every gateway client.
 * fsync() to the SD card is slow and varies widely; done in the message loop it held up
 * every client, including the RTU client at 30f, until it returned. The message loop now only formats the
 * file in memory and hands it over; the saver thread writes the latest copy (older ones not yet
 * written are dropped). A command accepted in the last few tens of milliseconds before bmsd dies or the
 * power fails can be lost. The point data itself stays with the message loop thread only.
 */
#define SAVE_PRIORITY 10
static pthread_mutex_t save_mx = PTHREAD_MUTEX_INITIALIZER;   /* QNX mutexes inherit priority */
static pthread_cond_t save_cv = PTHREAD_COND_INITIALIZER;
static char *save_text;                 /* newest file contents not yet taken by the saver, or NULL */
static size_t save_len;

/* hand every writable point's priority array to the saver: "<path>\t<priority>\t<value>\t<time>\t<origin>" per
   set slot (an older file without the last two columns still loads) */
static void save_state(void)
{
    if (!state_file)
        return;
    static const char header[] = "# bmsd command state; path\\tpriority\\tvalue\\ttime\\torigin\n";
    enum { LINE_MAX_LEN = sizeof(((struct bms_info *)0)->path) + 4 + 32 + 24 + BMS_ORIGIN_LEN };
    size_t slots = 0;
    for (int i = 0; i < npoints; i++)
        slots += (size_t)__builtin_popcount(points[i].pa_set);
    size_t cap = sizeof header + slots * LINE_MAX_LEN;
    char *text = malloc(cap);
    if (!text)
        return;
    size_t len = (size_t)snprintf(text, cap, "%s", header);
    for (int i = 0; i < npoints; i++)
        for (int s = 0; s < BMS_PRIORITIES; s++)
            if (points[i].pa_set & (1u << s))
                len += (size_t)snprintf(text + len, cap - len, "%s\t%d\t%.17g\t%lld\t%s\n", points[i].info.path,
                                        s + 1, points[i].pa[s], (long long)points[i].pa_ts[s],
                                        points[i].pa_origin[s]);
    pthread_mutex_lock(&save_mx);
    free(save_text);
    save_text = text;
    save_len = len;
    pthread_cond_signal(&save_cv);
    pthread_mutex_unlock(&save_mx);
}

static int load_state(void)
{
    FILE *f = state_file ? fopen(state_file, "r") : NULL;
    if (!f)
        return 0;
    char line[256], path[128], origin[BMS_ORIGIN_LEN];
    int prio, n = 0;
    double v;
    long long ts;
    while (fgets(line, sizeof line, f)) {
        ts = 0;
        origin[0] = '\0';
        if (line[0] == '#' || sscanf(line, "%127[^\t]\t%d\t%lf\t%lld\t%47[^\n]", path, &prio, &v, &ts, origin) < 3 ||
            prio < 1 || prio > BMS_PRIORITIES)
            continue;
        for (int i = 0; i < npoints; i++)
            if (points[i].info.writable && !strcmp(points[i].info.path, path)) {
                points[i].pa[prio - 1] = v;
                points[i].pa_set |= 1u << (prio - 1);
                /* a leased slot from a file without times starts its lease now, so it still ends */
                points[i].pa_ts[prio - 1] = ts ? ts : lease_s && (lease_mask & (1u << (prio - 1))) ? (long long)time(NULL) : 0;
                points[i].pa_pid[prio - 1] = -1;
                snprintf(points[i].pa_origin[prio - 1], BMS_ORIGIN_LEN, "%s", origin);
                points[i].cmd_seq++;
                n++;
            }
    }
    fclose(f);
    return n;
}

static void logmsg(int severity, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (have_slog)
        slog2c(logbuf, 0, (uint8_t)severity, line);
    if (verbose || severity <= SLOG2_WARNING)
        fprintf(stderr, "bmsd: %s\n", line);
}

/* saver thread: write the file next to the old one, fsync, then rename over it */
static void write_state(const char *text, size_t len)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmp", state_file);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1) {
        logmsg(SLOG2_WARNING, "state file %s: %s", tmp, strerror(errno));
        return;
    }
    ssize_t n = write(fd, text, len);
    int ok = n == (ssize_t)len && fsync(fd) == 0;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, state_file) != 0)
        logmsg(SLOG2_WARNING, "state file %s not saved: %s", state_file, strerror(errno));
}

static void *saver(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&save_mx);
        while (!save_text)
            pthread_cond_wait(&save_cv, &save_mx);
        char *text = save_text;
        size_t len = save_len;
        save_text = NULL;
        pthread_mutex_unlock(&save_mx);
        write_state(text, len);
        free(text);
    }
    return NULL;
}

static int start_saver(void)
{
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_RR);
    struct sched_param sp = {.sched_priority = SAVE_PRIORITY};
    pthread_attr_setschedparam(&a, &sp);
    pthread_t t;
    int rc = pthread_create(&t, &a, saver, NULL);
    pthread_attr_destroy(&a);
    if (rc != EOK) {
        fprintf(stderr, "bmsd: saver thread: %s\n", strerror(rc));
        return -1;
    }
    pthread_setname_np(t, "saver");
    return 0;
}

static uint64_t mono_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static const char *quality_name(int q)
{
    static const char *names[] = {"uninitialized", "ok", "stale", "comm-failure", "out-of-range", "invalid"};
    return (q >= 0 && q <= BMS_Q_INVALID) ? names[q] : "unknown";
}

static int effective_quality(const struct point *p)
{
    if (p->quality == BMS_Q_UNINIT || p->info.poll_ms <= 0 || !strcmp(p->info.protocol, "calculated"))
        return p->quality;
    if (p->source_time) {
        /* the source said when it measured the value: it is stale 3 intervals after that */
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        if (((int64_t)now.tv_sec - (int64_t)p->ts.tv_sec) * 1000 > 3ll * p->info.poll_ms)
            return BMS_Q_STALE;
    } else if (mono_now() - p->mono_ns > 3ull * (uint64_t)p->info.poll_ms * 1000000ull)
        return BMS_Q_STALE;
    return p->quality;
}

/* winning slot of the priority array: 0..15, or -1 if all relinquished */
static int winning_slot(const struct point *p)
{
    for (int i = 0; i < BMS_PRIORITIES; i++)
        if (p->pa_set & (1u << i))
            return i;
    return -1;
}

static struct point *find_point(const char *path)
{
    for (int i = 0; i < npoints; i++)
        if (!strcmp(points[i].info.path, path))
            return &points[i];
    return NULL;
}

static void set_value(struct point *p, double v, int quality, const struct timespec *src);

static void recalc_dependents(const struct point *changed)
{
    int idx = (int)(changed - points);
    for (int i = 0; i < npoints; i++) {
        struct point *c = &points[i];
        if (!c->calc_op || (c->calc_a != idx && c->calc_b != idx))
            continue;
        const struct point *a = &points[c->calc_a], *b = &points[c->calc_b];
        int qa = effective_quality(a), qb = effective_quality(b);
        if (qa == BMS_Q_UNINIT || qb == BMS_Q_UNINIT)
            continue;
        double r = 0;
        int q = (qa == BMS_Q_OK || qa == BMS_Q_RANGE) && (qb == BMS_Q_OK || qb == BMS_Q_RANGE) ? BMS_Q_OK : BMS_Q_INVALID;
        switch (c->calc_op) {
        case '+': r = a->value + b->value; break;
        case '-': r = a->value - b->value; break;
        case '*': r = a->value * b->value; break;
        case '/':
            if (fabs(b->value) < 1e-9) q = BMS_Q_INVALID;
            else r = a->value / b->value;
            break;
        }
        set_value(c, r, q, NULL);
    }
}

/* src: the source's own time of the value (DCMD_BMS_UPDATE_AT), or NULL to time-stamp it now */
static void set_value(struct point *p, double v, int quality, const struct timespec *src)
{
    if (quality == BMS_Q_OK && !isnan(p->info.min) && !isnan(p->info.max) && (v < p->info.min || v > p->info.max))
        quality = BMS_Q_RANGE;
    if (quality != BMS_Q_COMM && quality != BMS_Q_INVALID)
        p->value = v;
    if (p->quality != quality)
        logmsg(SLOG2_INFO, "%s quality %s -> %s", p->info.path, quality_name(p->quality), quality_name(quality));
    p->quality = quality;
    if (src)
        p->ts = *src;
    else
        clock_gettime(CLOCK_REALTIME, &p->ts);
    p->source_time = src != NULL;
    p->mono_ns = mono_now();
    p->update_seq++;
    iofunc_time_update(&p->attr);
    recalc_dependents(p);
}

static int format_value(char *buf, size_t n, const struct point *p, double v)
{
    if (p->info.is_bool)
        return snprintf(buf, n, "%s", v != 0 ? "true" : "false");
    return snprintf(buf, n, "%.6g", v);
}

static int format_line(const struct point *p, char *buf, size_t n)
{
    char val[48], ts[32] = "-";
    int q = effective_quality(p);
    format_value(val, sizeof val, p, p->value);
    if (p->quality != BMS_Q_UNINIT) {
        struct tm tm;
        gmtime_r(&p->ts.tv_sec, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
    }
    int len = snprintf(buf, n, "%s %s %s %s", q == BMS_Q_UNINIT ? "-" : val,
                       p->info.is_bool ? "-" : p->info.units, quality_name(q), ts);
    int slot = winning_slot(p);
    if (p->info.writable && slot >= 0) {
        format_value(val, sizeof val, p, p->pa[slot]);
        len += snprintf(buf + len, n - (size_t)len, " cmd=%s@%d", val, slot + 1);
    }
    len += snprintf(buf + len, n - (size_t)len, "\n");
    return len;
}

/* ---- resource-manager handlers ---- */

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    struct point *p = (struct point *)ocb->attr;
    char line[256];
    int len = format_line(p, line, sizeof line);
    off_t off = ocb->offset;
    size_t nbytes = 0;
    if (off < len) {
        nbytes = (size_t)(len - off);
        if (nbytes > _IO_READ_GET_NBYTES(msg))
            nbytes = _IO_READ_GET_NBYTES(msg);
    }
    if (nbytes) {
        MsgReply(ctp->rcvid, (long)nbytes, line + off, nbytes);
        ocb->offset += (off_t)nbytes;
    } else {
        MsgReply(ctp->rcvid, 0, NULL, 0);
    }
    ocb->attr->flags |= IOFUNC_ATTR_ATIME;
    return _RESMGR_NOREPLY;
}

static int parse_bool(const char *s, double *out)
{
    static const char *on[] = {"1", "true", "on", "active"}, *off[] = {"0", "false", "off", "inactive"};
    for (unsigned i = 0; i < 4; i++) {
        if (!strcasecmp(s, on[i])) { *out = 1; return 0; }
        if (!strcasecmp(s, off[i])) { *out = 0; return 0; }
    }
    return -1;
}

static void client_ids(resmgr_context_t *ctp, pid_t *pid, uid_t *uid)
{
    struct _client_info *ci = NULL;
    *pid = -1;
    *uid = (uid_t)-1;
    if (iofunc_client_info_ext(ctp, 0, &ci, 0) == EOK && ci) {
        *pid = ci->pid;
        *uid = ci->cred.euid;
        iofunc_client_info_ext_free(&ci);
    }
}

/* apply "<value>[@prio][#origin]" or "null@prio[#origin]"; returns EOK or an errno. The origin is how the writer
   names itself ("bacnet 192.168.1.20:47809", "ctrld flow-loop-1"); it is kept per slot with the pid and time. */
static int apply_command(struct point *p, char *text, pid_t pid, uid_t uid)
{
    char *nl = strpbrk(text, "\r\n");
    if (nl)
        *nl = '\0';
    while (*text == ' ' || *text == '\t')
        text++;
    char origin[BMS_ORIGIN_LEN] = "";
    /* the origin starts after the priority when there is one: a client that passes a user's value through
       ("50#x" + "@10#mqtt") must not lose its "@10" to the user's '#'; such a value then fails to parse */
    char *first_at = strchr(text, '@');
    char *hash = strchr(first_at ? first_at : text, '#');
    if (hash) {
        *hash = '\0';
        size_t k = 0;
        for (const char *c = hash + 1; *c && k < sizeof origin - 1; c++)
            if (*c >= 0x20 && *c < 0x7f)        /* printable ASCII only: it goes into the log and the state file */
                origin[k++] = *c;
        origin[k] = '\0';
    }
    int prio = BMS_DEFAULT_PRIORITY;
    char *at = strchr(text, '@');
    if (at) {
        *at = '\0';
        char *end;
        long pr = strtol(at + 1, &end, 10);
        if (*end || pr < 1 || pr > BMS_PRIORITIES)
            return EINVAL;
        prio = (int)pr;
    }
    if (prio == 6)          /* reserved for minimum on/off in BACnet; not usable for commands */
        return EINVAL;
    int slot = prio - 1;
    if (!strcasecmp(text, "null")) {
        p->pa_set &= ~(1u << slot);
        p->pa_origin[slot][0] = '\0';
        p->pa_pid[slot] = 0;
        p->pa_ts[slot] = 0;
        logmsg(SLOG2_INFO, "write %s relinquish @%d by pid %d uid %d%s%s%s", p->info.path, prio, (int)pid, (int)uid,
               origin[0] ? " (" : "", origin, origin[0] ? ")" : "");
    } else {
        double v;
        if (p->info.is_bool) {
            if (parse_bool(text, &v))
                return EINVAL;
        } else {
            char *end;
            v = strtod(text, &end);
            if (end == text || *end || !isfinite(v))
                return EINVAL;
            if ((!isnan(p->info.min) && v < p->info.min) || (!isnan(p->info.max) && v > p->info.max))
                return ERANGE;
        }
        p->pa[slot] = v;
        p->pa_set |= 1u << slot;
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        memcpy(p->pa_origin[slot], origin, sizeof origin);
        p->pa_pid[slot] = (int32_t)pid;
        p->pa_ts[slot] = (int64_t)now.tv_sec;
        char val[48];
        format_value(val, sizeof val, p, v);
        logmsg(SLOG2_INFO, "write %s = %s @%d by pid %d uid %d%s%s%s", p->info.path, val, prio, (int)pid, (int)uid,
               origin[0] ? " (" : "", origin, origin[0] ? ")" : "");
    }
    p->cmd_seq++;
    iofunc_time_update(&p->attr);
    save_state();
    return EOK;
}

/* override review: an override at a reviewed priority whose review-by time has passed is OVERDUE. bmsd keeps it
   and warns (slog2) once, then again every -L seconds while nobody renews or releases it. On an -A point it is
   released instead. Runs in the message-loop thread (after a message, or when dispatch_block() times out), so it
   needs no lock and no extra channel connection. */
static void review_overrides(void)
{
    if (!lease_s)
        return;
    static uint64_t last;
    uint64_t m = mono_now();
    if (m - last < 500000000ull)
        return;
    last = m;
    int64_t now = (int64_t)time(NULL), changed = 0;
    for (int i = 0; i < npoints; i++) {
        struct point *p = &points[i];
        for (int s = 0; s < BMS_PRIORITIES; s++) {
            int64_t due = slot_expiry(p, s);
            if (!due || now < due)
                continue;
            int fresh = p->overdue_ts[s] != p->pa_ts[s];
            if (!p->auto_release && !fresh && now - p->overdue_log[s] < lease_s)
                continue;
            char val[48], since[32];
            format_value(val, sizeof val, p, p->pa[s]);
            struct tm tm;
            time_t t = (time_t)p->pa_ts[s];
            gmtime_r(&t, &tm);
            strftime(since, sizeof since, "%Y-%m-%dT%H:%M:%SZ", &tm);
            const char *who = p->pa_origin[s][0] ? p->pa_origin[s] : "an unnamed writer";
            if (p->auto_release) {
                logmsg(SLOG2_WARNING, "write %s relinquish @%d: override overdue, released (auto-release point; "
                       "%s held by %s since %s)", p->info.path, s + 1, val, who, since);
                p->pa_set &= ~(1u << s);
                p->pa_origin[s][0] = '\0';
                p->pa_pid[s] = 0;
                p->pa_ts[s] = 0;
                p->cmd_seq++;
                iofunc_time_update(&p->attr);
                changed++;
            } else {
                logmsg(SLOG2_WARNING, "override OVERDUE %s @%d: %s held by %s since %s, review was due %lld min ago; "
                       "renew it or release it", p->info.path, s + 1, val, who, since, (long long)(now - due) / 60);
                p->overdue_ts[s] = p->pa_ts[s];
                p->overdue_log[s] = now;
            }
        }
    }
    if (changed)
        save_state();
}

/* -A: the points whose overdue overrides bmsd may release itself */
static int load_release(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "bmsd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[160];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0] || line[0] == '#')
            continue;
        int k = 0;
        while (k < npoints && strcmp(points[k].info.path, line))
            k++;
        if (k == npoints) {
            fprintf(stderr, "bmsd: %s: no point %s (ignored)\n", file, line);
            continue;
        }
        points[k].auto_release = 1;
        n++;
    }
    fclose(f);
    return n;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    struct point *p = (struct point *)ocb->attr;
    if (!p->info.writable)
        return EROFS;
    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    char text[128];
    if (nbytes == 0 || nbytes >= sizeof text)
        return EINVAL;
    if (resmgr_msgget(ctp, text, nbytes, sizeof(msg->i)) != (ssize_t)nbytes)
        return EIO;
    text[nbytes] = '\0';
    pid_t pid;
    uid_t uid;
    client_ids(ctp, &pid, &uid);
    status = apply_command(p, text, pid, uid);
    if (status != EOK)
        return status;
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;
    struct point *p = (struct point *)ocb->attr;
    void *data = _DEVCTL_DATA(msg->i);
    size_t out = 0;
    switch (msg->i.dcmd) {
    case DCMD_BMS_UPDATE: {
        pid_t pid;
        uid_t uid;
        client_ids(ctp, &pid, &uid);
        if (uid != 0 && uid != client_uid)
            return EPERM;           /* only the gateway's protocol clients feed field values */
        if (msg->i.nbytes < sizeof(struct bms_update))
            return EINVAL;
        struct bms_update u;
        memcpy(&u, data, sizeof u);
        if (u.quality != BMS_Q_OK && u.quality != BMS_Q_COMM)
            return EINVAL;
        set_value(p, u.value, u.quality, NULL);
        break;
    }
    case DCMD_BMS_UPDATE_AT: {
        pid_t pid;
        uid_t uid;
        client_ids(ctp, &pid, &uid);
        if (uid != 0 && uid != client_uid)
            return EPERM;
        if (msg->i.nbytes < sizeof(struct bms_update_at))
            return EINVAL;
        struct bms_update_at u;
        memcpy(&u, data, sizeof u);
        if ((u.quality != BMS_Q_OK && u.quality != BMS_Q_COMM) || u.ts_nsec < 0 || u.ts_nsec >= 1000000000)
            return EINVAL;
        struct timespec now, src = {.tv_sec = (time_t)u.ts_sec, .tv_nsec = u.ts_nsec};
        clock_gettime(CLOCK_REALTIME, &now);
        if (src.tv_sec > now.tv_sec + BMS_MAX_FUTURE_S)
            return EINVAL;          /* a wrong clock or feed: refuse rather than show the value as fresh */
        /* the value the point already has, or an older one (a retained message replayed on reconnect) */
        if (p->quality != BMS_Q_UNINIT && p->source_time &&
            (src.tv_sec < p->ts.tv_sec || (src.tv_sec == p->ts.tv_sec && src.tv_nsec <= p->ts.tv_nsec)))
            break;
        set_value(p, u.value, u.quality, &src);
        break;
    }
    case DCMD_BMS_COMMAND: {
        struct bms_command c = {0};
        int slot = winning_slot(p);
        c.active = slot >= 0;
        c.priority = slot + 1;
        c.value = slot >= 0 ? p->pa[slot] : 0;
        c.seq = p->cmd_seq;
        memcpy(data, &c, sizeof c);
        out = sizeof c;
        break;
    }
    case DCMD_BMS_READ: {
        struct bms_value r = {0};
        int slot = winning_slot(p);
        r.value = p->value;
        r.quality = effective_quality(p);
        r.is_bool = p->info.is_bool;
        r.ts_sec = p->quality == BMS_Q_UNINIT ? 0 : (int64_t)p->ts.tv_sec;
        r.ts_nsec = (int32_t)p->ts.tv_nsec;
        r.cmd_priority = slot + 1;
        r.cmd_value = slot >= 0 ? p->pa[slot] : 0;
        r.update_seq = p->update_seq;
        memcpy(data, &r, sizeof r);
        out = sizeof r;
        break;
    }
    case DCMD_BMS_PA: {
        struct bms_priority_array pa = {0};
        pa.set = p->pa_set;
        pa.cmd_seq = p->cmd_seq;
        memcpy(pa.value, p->pa, sizeof pa.value);
        memcpy(data, &pa, sizeof pa);
        out = sizeof pa;
        break;
    }
    case DCMD_BMS_PA_ORIGIN: {
        struct bms_pa_origin po;
        memset(&po, 0, sizeof po);
        po.set = p->pa_set;
        po.cmd_seq = p->cmd_seq;
        for (int s = 0; s < BMS_PRIORITIES; s++)
            if (p->pa_set & (1u << s)) {
                po.pid[s] = p->pa_pid[s];
                po.ts_sec[s] = p->pa_ts[s];
                memcpy(po.origin[s], p->pa_origin[s], BMS_ORIGIN_LEN);
            }
        memcpy(data, &po, sizeof po);
        out = sizeof po;
        break;
    }
    case DCMD_BMS_LEASE: {
        struct bms_lease l;
        memset(&l, 0, sizeof l);
        l.lease_s = lease_s;
        l.mask = lease_s ? lease_mask : 0;
        for (int s = 0; s < BMS_PRIORITIES; s++)
            l.expires[s] = slot_expiry(p, s);
        memcpy(data, &l, sizeof l);
        out = sizeof l;
        break;
    }
    case DCMD_BMS_INFO:
        memcpy(data, &p->info, sizeof p->info);
        out = sizeof p->info;
        break;
    default:
        return ENOSYS;
    }
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = (uint32_t)out;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + out);
}

/* ---- points.conf ---- */

static double num_or_nan(const char *s)
{
    return strcmp(s, "-") ? strtod(s, NULL) : NAN;
}

static int load_points(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "bmsd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    int lineno = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        if (npoints == MAX_POINTS) {
            fprintf(stderr, "bmsd: more than %d points\n", MAX_POINTS);
            break;
        }
        char *col[13];
        int n = 0;
        char *save, *tok = strtok_r(line, "\t\n", &save);
        while (tok && n < 13) {
            col[n++] = tok;
            tok = strtok_r(NULL, "\t\n", &save);
        }
        if (n != 13) {
            fprintf(stderr, "bmsd: %s:%d: expected 13 columns, got %d\n", file, lineno, n);
            fclose(f);
            return -1;
        }
        struct point *p = &points[npoints++];
        memset(p, 0, sizeof *p);
        struct bms_info *i = &p->info;
        snprintf(i->path, sizeof i->path, "%s", col[0]);
        i->is_bool = !strcmp(col[1], "bool");
        snprintf(i->protocol, sizeof i->protocol, "%s", col[2]);
        snprintf(i->connection, sizeof i->connection, "%s", col[3]);
        i->device = atoi(col[4]);
        snprintf(i->locator, sizeof i->locator, "%s", col[5]);
        snprintf(i->encoding, sizeof i->encoding, "%s", col[6]);
        i->scale = strtod(col[7], NULL);
        i->writable = !strcmp(col[8], "rw");
        i->min = num_or_nan(col[9]);
        i->max = num_or_nan(col[10]);
        i->poll_ms = atoi(col[11]);
        snprintf(i->units, sizeof i->units, "%s", col[12]);
    }
    fclose(f);
    /* resolve calculated points: "div(a,b)" */
    static const struct { const char *name; int op; } ops[] = {{"add", '+'}, {"sub", '-'}, {"mul", '*'}, {"div", '/'}};
    for (int k = 0; k < npoints; k++) {
        struct point *p = &points[k];
        if (strcmp(p->info.protocol, "calculated"))
            continue;
        char name[8], a[96], b[96];
        if (sscanf(p->info.locator, "%7[a-z](%95[^,],%95[^)])", name, a, b) != 3) {
            fprintf(stderr, "bmsd: %s: bad calculation %s\n", p->info.path, p->info.locator);
            return -1;
        }
        for (unsigned o = 0; o < sizeof ops / sizeof ops[0]; o++)
            if (!strcmp(name, ops[o].name))
                p->calc_op = ops[o].op;
        struct point *pa = find_point(a), *pb = find_point(b);
        if (!p->calc_op || !pa || !pb) {
            fprintf(stderr, "bmsd: %s: cannot resolve %s\n", p->info.path, p->info.locator);
            return -1;
        }
        p->calc_a = (int)(pa - points);
        p->calc_b = (int)(pb - points);
    }
    return npoints;
}

int main(int argc, char **argv)
{
    const char *conf = NULL;
    gid_t write_gid = 0;
    int opt;
    client_uid = geteuid();
    while ((opt = getopt(argc, argv, "c:g:s:u:L:M:A:v")) != -1) {
        switch (opt) {
        case 'c': conf = optarg; break;
        case 'g': write_gid = (gid_t)atoi(optarg); break;
        case 's': state_file = optarg; break;
        case 'u': client_uid = (uid_t)atoi(optarg); break;
        case 'L': lease_s = atoi(optarg); break;
        case 'M': {               /* "8", "7,8" or "3-8" */
            lease_mask = 0;
            for (char *tok = strtok(optarg, ","); tok; tok = strtok(NULL, ",")) {
                int a = atoi(tok), b = strchr(tok, '-') ? atoi(strchr(tok, '-') + 1) : a;
                for (int k = a; k >= 1 && k <= b && k <= BMS_PRIORITIES; k++)
                    lease_mask |= 1u << (k - 1);
            }
            break;
        }
        case 'A': release_file = optarg; break;
        case 'v': verbose = 1; break;
        default:
            fprintf(stderr, "usage: bmsd -c points.conf [-g write-gid] [-s state-file] [-u client-uid] [-L review-s [-M priorities] [-A release-file]] [-v]\n");
            return 2;
        }
    }
    if (!conf) {
        fprintf(stderr, "usage: bmsd -c points.conf [-g write-gid] [-s state-file] [-u client-uid] [-L review-s [-M priorities] [-A release-file]] [-v]\n");
        return 2;
    }
    if (load_points(conf) <= 0)
        return 1;
    int nrelease = release_file ? load_release(release_file) : 0;
    if (nrelease < 0)
        return 1;
    int restored = load_state();
    if (state_file && start_saver() != 0)
        return 1;

    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers = 1;
    cfg.buffer_set_name = "bmsd";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "bmsd";
    cfg.buffer_config[0].num_pages = 8;
    have_slog = slog2_register(&cfg, &logbuf, 0) == 0;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        perror("bmsd: dispatch_create");
        return 1;
    }
    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.write = io_write;
    io_funcs.devctl = io_devctl;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    for (int k = 0; k < npoints; k++) {
        struct point *p = &points[k];
        mode_t mode = p->info.writable ? 0664 : 0444;
        iofunc_attr_init(&p->attr, S_IFCHR | mode, NULL, NULL);
        p->attr.uid = 0;
        p->attr.gid = write_gid;
        char path[128];
        snprintf(path, sizeof path, BMS_PREFIX "/%s", p->info.path);
        if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &p->attr) == -1) {
            fprintf(stderr, "bmsd: resmgr_attach %s: %s\n", path, strerror(errno));
            return 1;
        }
    }
    logmsg(SLOG2_INFO, "serving %d points under " BMS_PREFIX " (writers gid %d, client uid %d), %d commands restored",
           npoints, (int)write_gid, (int)client_uid, restored);

    if (lease_s)
        logmsg(SLOG2_INFO, "override review: an override at a reviewed priority (mask 0x%x) is overdue %d s after "
               "its last write; %d points release it then, the rest escalate", lease_mask, lease_s, nrelease);
    /* wake at least once a second, so reviews fall due on time even when no client is talking to us */
    struct timespec tick = {.tv_sec = 1, .tv_nsec = 0};
    if (lease_s && dispatch_timeout(dpp, &tick) == -1)
        fprintf(stderr, "bmsd: dispatch_timeout: %s (reviews fall due at the next message)\n", strerror(errno));
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        dispatch_context_t *got = dispatch_block(ctp);
        if (!got) {
            if (errno == ETIMEDOUT || errno == EINTR) {
                review_overrides();
                continue;
            }
            perror("bmsd: dispatch_block");
            return 1;
        }
        ctp = got;
        dispatch_handler(ctp);
        review_overrides();
    }
}
