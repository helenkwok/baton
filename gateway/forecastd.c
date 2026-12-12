/*
 * forecastd - forecasts gateway points from their own history and the Open-Meteo hourly weather forecast.
 *
 * Reads the forecast points of one connection from points.conf (protocol forecast; locator
 * "<target>@<hours>h" for a forecast, "mae:<target>@<hours>h" for its mean absolute error over the last
 * 24 hours) and the site from connections.conf (latitude=, longitude=, optional url= and proxy=).
 *
 * Every 5 minutes it reads each target from /dev/bms (DCMD_BMS_READ) and adds the value to the mean of the
 * current hour; at the end of each hour that mean becomes one sample (kept for 14 days, saved in the state
 * file so a restart keeps the history). Every hour it fetches the hourly outdoor temperature and solar
 * radiation for the past days and the next two days, fits a ridge regression per target
 *     value(hour) = b0 + b1*temperature + b2*solar + b3..b6*(daily cycle, sin/cos of 1x and 2x the local hour)
 *                   + b7*weekend
 * on its samples and the weather of those hours, and publishes the prediction for <hours> ahead using the
 * forecast weather of that hour. Each forecast is remembered; when its hour has passed, the error against the
 * real hourly mean feeds the mae points. The state file also keeps the forecasts still waiting for their hour
 * and the errors of the last MAE_WINDOW hours, so the mae points cover that window across restarts
 * (forecastcore.c). Nothing is published until a target has MIN_SAMPLES hours.
 *
 * Weather data: Open-Meteo (CC BY 4.0, https://open-meteo.com/en/license); the free API is for non-commercial use.
 *
 * usage: forecastd -c points.conf -k connections.conf -n <connection> [-s statefile] [-v]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "bms.h"
#include "forecastcore.h"

#define MAX_POINTS 16
#define MAX_TARGETS 8
#define WX_HOURS (16 * 24 + 48)
#define MIN_SAMPLES 24
#define SAMPLE_S 300
#define DEFAULT_URL "https://api.open-meteo.com/v1/forecast"
#define USER_AGENT "qnx-building-gateway-forecastd/1.0"

struct fpoint {
    char path[64];
    int fd;
    int target;                 /* index into tg[] */
    int hours;
    int mae;
};

static struct target tg[MAX_TARGETS];
static int ntg;
static struct fpoint pts[MAX_POINTS];
static int npts;
static int verbose;
static volatile sig_atomic_t stop;

/* weather: hourly series from Open-Meteo */
static long wx_hour[WX_HOURS];
static double wx_temp[WX_HOURS], wx_solar[WX_HOURS];
static int wx_n;
static long wx_utc_offset;      /* seconds; for the local hour of the daily cycle */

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

static int open_point(const char *path)
{
    char dev[160];
    snprintf(dev, sizeof dev, "%s/%s", BMS_PREFIX, path);
    int fd = open(dev, O_RDONLY);
    if (fd == -1)
        fprintf(stderr, "forecastd: %s: %s (is bmsd running?)\n", dev, strerror(errno));
    return fd;
}

static int find_target(const char *path)
{
    for (int i = 0; i < ntg; i++)
        if (!strcmp(tg[i].path, path))
            return i;
    if (ntg == MAX_TARGETS)
        return -1;
    struct target *t = &tg[ntg];
    memset(t, 0, sizeof *t);
    snprintf(t->path, sizeof t->path, "%s", path);
    if ((t->fd = open_point(path)) == -1)
        return -1;
    return ntg++;
}

static int load_points(const char *file, const char *conn)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "forecastd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *col[13];
        if (split_tabs(line, col, 13) != 13 || strcmp(col[2], "forecast") || strcmp(col[3], conn))
            continue;
        struct fpoint *p = &pts[npts];
        snprintf(p->path, sizeof p->path, "%s", col[0]);
        const char *loc = col[5];
        p->mae = !strncmp(loc, "mae:", 4);
        if (p->mae)
            loc += 4;
        char target[64];
        const char *at = strchr(loc, '@');
        if (!at || (size_t)(at - loc) >= sizeof target || sscanf(at, "@%dh", &p->hours) != 1 || p->hours < 1
            || p->hours > 48) {
            fprintf(stderr, "forecastd: %s: bad locator %s\n", p->path, col[5]);
            continue;
        }
        memcpy(target, loc, (size_t)(at - loc));
        target[at - loc] = '\0';
        if ((p->target = find_target(target)) < 0 || (p->fd = open_point(p->path)) == -1) {
            fclose(f);
            return -1;
        }
        npts++;
    }
    fclose(f);
    return npts;
}

/* connections.conf: "<name>\tkey=value key=value ..." */
static int load_connection(const char *file, const char *conn, char *kv, size_t kvlen)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "forecastd: %s: %s\n", file, strerror(errno));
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
        fprintf(stderr, "forecastd: connection %s not in %s\n", conn, file);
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

/* ---- state file ---- */

static int save_state(const char *file)
{
    if (!file)
        return 0;
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", file);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    fc_save(f, tg, ntg);
    int rc = fclose(f);
    return rc == 0 ? rename(tmp, file) : -1;
}

static void load_state(const char *file)
{
    FILE *f = file ? fopen(file, "r") : NULL;
    if (!f)
        return;
    int n = fc_load(f, tg, ntg);
    fclose(f);
    fprintf(stderr, "forecastd: %d state lines from %s\n", n, file);
}

/* ---- weather ---- */

struct body {
    char *buf;
    size_t len, cap;
};

static size_t on_data(char *data, size_t size, size_t n, void *arg)
{
    struct body *b = arg;
    size_t add = size * n;
    if (b->len + add + 1 > b->cap) {
        size_t cap = (b->len + add + 1) * 2;
        if (cap > (1u << 20))
            return 0;
        char *p = realloc(b->buf, cap);
        if (!p)
            return 0;
        b->buf = p;
        b->cap = cap;
    }
    memcpy(b->buf + b->len, data, add);
    b->len += add;
    b->buf[b->len] = '\0';
    return add;
}

/* parse the JSON array of numbers after "<key>":[ ... ]; null becomes NAN */
static int json_array(const char *json, const char *key, double *out, int max)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":[", key);
    const char *s = strstr(json, pat);
    if (!s)
        return -1;
    s += strlen(pat);
    int n = 0;
    while (*s && *s != ']' && n < max) {
        if (!strncmp(s, "null", 4)) {
            out[n++] = NAN;
            s += 4;
        } else {
            char *e;
            double v = strtod(s, &e);
            if (e == s)
                return -1;
            out[n++] = v;
            s = e;
        }
        if (*s == ',')
            s++;
    }
    return n;
}

static int fetch_weather(CURL *c, const char *base, const char *lat, const char *lon)
{
    char url[512];
    snprintf(url, sizeof url, "%s?latitude=%s&longitude=%s&timezone=auto&timeformat=unixtime&past_days=14"
             "&forecast_days=2&hourly=temperature_2m,shortwave_radiation", base, lat, lon);
    struct body b = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    int ok = -1;
    if (rc != CURLE_OK || status != 200 || !b.buf) {
        fprintf(stderr, "forecastd: %s: %s (HTTP %ld)\n", base, rc != CURLE_OK ? curl_easy_strerror(rc) : "bad status",
                status);
    } else {
        static double t[WX_HOURS];
        const char *hourly = strstr(b.buf, "\"hourly\":{");
        const char *off = strstr(b.buf, "\"utc_offset_seconds\":");
        int n1 = hourly ? json_array(hourly, "time", t, WX_HOURS) : -1;
        int n2 = hourly ? json_array(hourly, "temperature_2m", wx_temp, WX_HOURS) : -1;
        int n3 = hourly ? json_array(hourly, "shortwave_radiation", wx_solar, WX_HOURS) : -1;
        if (n1 > 0 && n1 == n2 && n1 == n3) {
            for (int i = 0; i < n1; i++)
                wx_hour[i] = (long)(t[i] / 3600.0);
            wx_n = n1;
            wx_utc_offset = off ? strtol(off + strlen("\"utc_offset_seconds\":"), NULL, 10) : 0;
            ok = 0;
            if (verbose)
                fprintf(stderr, "forecastd: weather %d hours, offset %ld s\n", wx_n, wx_utc_offset);
        } else {
            fprintf(stderr, "forecastd: unexpected Open-Meteo answer\n");
        }
    }
    free(b.buf);
    return ok;
}

static int weather_at(long hour, double *temp, double *solar)
{
    for (int i = 0; i < wx_n; i++)
        if (wx_hour[i] == hour) {
            if (isnan(wx_temp[i]) || isnan(wx_solar[i]))
                return -1;
            *temp = wx_temp[i];
            *solar = wx_solar[i];
            return 0;
        }
    return -1;
}

static int features(long hour, double *x)
{
    double temp, solar;
    if (weather_at(hour, &temp, &solar))
        return -1;
    long local = hour * 3600 + wx_utc_offset;
    double h = (double)((local % 86400 + 86400) % 86400) / 3600.0;
    long day = (local >= 0 ? local : local - 86399) / 86400;
    int wday = (int)(((day + 4) % 7 + 7) % 7);          /* 1970-01-01 was a Thursday; 0 = Sunday */
    x[0] = 1.0;
    x[1] = temp;
    x[2] = solar / 100.0;
    x[3] = sin(2 * M_PI * h / 24);
    x[4] = cos(2 * M_PI * h / 24);
    x[5] = sin(4 * M_PI * h / 24);
    x[6] = cos(4 * M_PI * h / 24);
    x[7] = (wday == 0 || wday == 6) ? 1.0 : 0.0;
    return 0;
}

/* ---- ridge regression: (X'X + lambda*I') b = X'y, solved by Cholesky; the intercept is not penalised ---- */

static int fit(struct target *t)
{
    double a[NFEAT][NFEAT] = {{0}}, r[NFEAT] = {0}, x[NFEAT];
    int n = 0;
    for (int k = 0; k < t->h_n; k++) {
        if (features(t->h_hour[k], x))
            continue;
        for (int i = 0; i < NFEAT; i++) {
            r[i] += x[i] * t->h_val[k];
            for (int j = 0; j < NFEAT; j++)
                a[i][j] += x[i] * x[j];
        }
        n++;
    }
    if (n < MIN_SAMPLES)
        return -1;
    for (int i = 1; i < NFEAT; i++)
        a[i][i] += 0.1 * n / 24.0;
    /* Cholesky a = L L' in place (lower triangle) */
    for (int j = 0; j < NFEAT; j++) {
        double d = a[j][j];
        for (int k = 0; k < j; k++)
            d -= a[j][k] * a[j][k];
        if (d <= 1e-12)
            return -1;
        a[j][j] = sqrt(d);
        for (int i = j + 1; i < NFEAT; i++) {
            double s = a[i][j];
            for (int k = 0; k < j; k++)
                s -= a[i][k] * a[j][k];
            a[i][j] = s / a[j][j];
        }
    }
    double y[NFEAT];
    for (int i = 0; i < NFEAT; i++) {
        double s = r[i];
        for (int k = 0; k < i; k++)
            s -= a[i][k] * y[k];
        y[i] = s / a[i][i];
    }
    for (int i = NFEAT - 1; i >= 0; i--) {
        double s = y[i];
        for (int k = i + 1; k < NFEAT; k++)
            s -= a[k][i] * t->coef[k];
        t->coef[i] = s / a[i][i];
    }
    t->fitted = 1;
    if (verbose)
        fprintf(stderr, "forecastd: %s fitted on %d hours: b0 %.3g temp %.3g solar %.3g\n", t->path, n, t->coef[0],
                t->coef[1], t->coef[2]);
    return 0;
}

static int predict(const struct target *t, long hour, double *out)
{
    double x[NFEAT];
    if (!t->fitted || features(hour, x))
        return -1;
    double v = 0;
    for (int i = 0; i < NFEAT; i++)
        v += t->coef[i] * x[i];
    *out = v;
    return 0;
}

static void push(const struct fpoint *p, double v)
{
    struct bms_update u = {.value = v, .quality = BMS_Q_OK};
    int rc = devctl(p->fd, DCMD_BMS_UPDATE, &u, sizeof u, NULL);
    if (rc != EOK)
        fprintf(stderr, "forecastd: update %s: %s\n", p->path, strerror(rc));
}

static int publish(long now_hour)
{
    int remembered = 0;
    for (int i = 0; i < npts; i++) {
        struct fpoint *p = &pts[i];
        struct target *t = &tg[p->target];
        if (p->mae) {
            double mae;
            if (fc_mae(t, p->hours, now_hour, &mae))
                push(p, mae);
            continue;
        }
        double v;
        long hour = now_hour + p->hours;
        if (predict(t, hour, &v))
            continue;
        push(p, v);
        /* remember the forecast for its hour (once per hour and horizon), to measure its error later */
        remembered += fc_remember(t, hour, p->hours, v);
        if (verbose)
            fprintf(stderr, "forecastd: %s = %.3g\n", p->path, v);
    }
    return remembered;
}

/* read every target and add it to its hour; close finished hours into samples */
static int sample(long now_hour)
{
    int closed = 0;
    for (int i = 0; i < ntg; i++) {
        struct target *t = &tg[i];
        if (t->hour && t->hour != now_hour) {
            if (t->count)
                fc_add_sample(t, t->hour, t->sum / t->count);
            t->sum = 0;
            t->count = 0;
            closed = 1;
        }
        t->hour = now_hour;
        struct bms_value v;
        if (devctl(t->fd, DCMD_BMS_READ, &v, sizeof v, NULL) == EOK && v.quality == BMS_Q_OK) {
            t->sum += v.value;
            t->count++;
        }
    }
    return closed;
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char **argv)
{
    const char *points = NULL, *conns = NULL, *conn = NULL, *state = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:k:n:s:v")) != -1) {
        switch (opt) {
        case 'c': points = optarg; break;
        case 'k': conns = optarg; break;
        case 'n': conn = optarg; break;
        case 's': state = optarg; break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (!points || !conns || !conn)
        goto usage;

    char kv[512], lat[32], lon[32], base[256], proxy[256];
    if (load_connection(conns, conn, kv, sizeof kv) || load_points(points, conn) < 0)
        return 1;
    if (!npts) {
        fprintf(stderr, "forecastd: no forecast points for connection %s\n", conn);
        return 1;
    }
    if (!kv_get(kv, "latitude", lat, sizeof lat) || !kv_get(kv, "longitude", lon, sizeof lon)) {
        fprintf(stderr, "forecastd: connection %s needs latitude= and longitude=\n", conn);
        return 1;
    }
    if (!kv_get(kv, "url", base, sizeof base))
        snprintf(base, sizeof base, "%s", DEFAULT_URL);
    load_state(state);

    if (curl_global_init(CURL_GLOBAL_DEFAULT))
        return 1;
    CURL *c = curl_easy_init();
    if (!c)
        return 1;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    if (access("/etc/ssl/certs", R_OK) == 0)
        curl_easy_setopt(c, CURLOPT_CAPATH, "/etc/ssl/certs");
    if (kv_get(kv, "proxy", proxy, sizeof proxy))
        curl_easy_setopt(c, CURLOPT_PROXY, proxy);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    fprintf(stderr, "forecastd: %d points on %d targets for %s,%s\n", npts, ntg, lat, lon);

    long wx_fetched = -1;
    while (!stop) {
        long now_hour = (long)(time(NULL) / 3600);
        int closed = sample(now_hour);
        if (wx_fetched != now_hour && fetch_weather(c, base, lat, lon) == 0) {
            wx_fetched = now_hour;
            for (int i = 0; i < ntg; i++)
                fit(&tg[i]);
        }
        /* save when an hour closed (new sample, new errors) or a new forecast was remembered, so a restart
           keeps the history, the forecasts still waiting for their hour and the error window */
        if (publish(now_hour) || closed)
            save_state(state);
        for (int waited = 0; waited < SAMPLE_S && !stop; waited++)
            sleep(1);
    }
    save_state(state);
    curl_easy_cleanup(c);
    curl_global_cleanup();
    return 0;

usage:
    fprintf(stderr, "usage: forecastd -c points.conf -k connections.conf -n <connection> [-s statefile] [-v]\n");
    return 2;
}
