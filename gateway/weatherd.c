/*
 * weatherd - Open-Meteo client for one weather connection; feeds bmsd over devctl.
 *
 * Reads the points of one connection from points.conf (protocol open-meteo; the locator is an
 * Open-Meteo "current" variable such as temperature_2m) and the site from connections.conf
 * (latitude=, longitude=, optional url= and proxy=). Every interval (the shortest poll-ms of the
 * points) it asks for all variables in one HTTPS request and pushes each value to /dev/bms/<path>.
 * On a failed request the points are marked comm-failure and the request is retried after a minute.
 *
 * Open-Meteo data is CC BY 4.0 (https://open-meteo.com/en/license); the free API is for
 * non-commercial use. A site without direct internet access can set proxy=http://host:port.
 *
 * usage: weatherd -c points.conf -k connections.conf -n <connection> [-v]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "bms.h"

#define MAX_POINTS 32
#define RETRY_MS 60000u
#define DEFAULT_URL "https://api.open-meteo.com/v1/forecast"
#define USER_AGENT "qnx-building-gateway-weatherd/1.0"

struct wpoint {
    char path[64];
    char field[48];
    int fd;
};

static struct wpoint pts[MAX_POINTS];
static int npts;
static unsigned poll_ms;
static int verbose;
static volatile sig_atomic_t stop;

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

static int load_points(const char *file, const char *conn)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "weatherd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *col[13];
        if (split_tabs(line, col, 13) != 13 || strcmp(col[2], "open-meteo") || strcmp(col[3], conn))
            continue;
        struct wpoint *p = &pts[npts];
        snprintf(p->path, sizeof p->path, "%s", col[0]);
        snprintf(p->field, sizeof p->field, "%s", col[5]);
        unsigned ms = (unsigned)strtoul(col[11], NULL, 10);
        if (ms && (!poll_ms || ms < poll_ms))
            poll_ms = ms;
        char path[160];
        snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, p->path);
        if ((p->fd = open(path, O_RDONLY)) == -1) {
            fprintf(stderr, "weatherd: %s: %s (is bmsd running?)\n", path, strerror(errno));
            fclose(f);
            return -1;
        }
        npts++;
    }
    fclose(f);
    if (!poll_ms)
        poll_ms = 900000;
    return npts;
}

/* connections.conf: "<name>\tkey=value key=value ..." */
static int load_connection(const char *file, const char *conn, char *kv, size_t kvlen)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "weatherd: %s: %s\n", file, strerror(errno));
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
        fprintf(stderr, "weatherd: connection %s not in %s\n", conn, file);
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

static void push(struct wpoint *p, double v, int quality)
{
    struct bms_update u = {.value = v, .quality = quality};
    int rc = devctl(p->fd, DCMD_BMS_UPDATE, &u, sizeof u, NULL);
    if (rc != EOK)
        fprintf(stderr, "weatherd: update %s: %s\n", p->path, strerror(rc));
}

struct body {
    char buf[16384];
    size_t len;
};

static size_t on_data(char *data, size_t size, size_t n, void *arg)
{
    struct body *b = arg;
    size_t add = size * n;
    if (b->len + add >= sizeof b->buf)
        return 0;   /* larger than any answer to this request; abort it */
    memcpy(b->buf + b->len, data, add);
    b->len += add;
    b->buf[b->len] = '\0';
    return add;
}

/*
 * Find "<field>": <number> inside the response's "current" object. The object is flat (numbers and
 * a time string), so the first '}' after it closes it; "current_units" is a different key.
 */
static int current_value(const char *json, const char *field, double *out)
{
    const char *cur = strstr(json, "\"current\":{");
    if (!cur)
        return -1;
    cur += strlen("\"current\":{");
    const char *end = strchr(cur, '}');
    if (!end)
        return -1;
    char key[64];
    snprintf(key, sizeof key, "\"%s\":", field);
    const char *s = strstr(cur, key);
    if (!s || s > end)
        return -1;
    s += strlen(key);
    char *e;
    double v = strtod(s, &e);
    if (e == s)
        return -1;      /* null: no value for this variable */
    *out = v;
    return 0;
}

static int poll_once(CURL *c, const char *base, const char *lat, const char *lon)
{
    char url[1024];
    int n = snprintf(url, sizeof url, "%s?latitude=%s&longitude=%s&timezone=GMT&current=", base, lat, lon);
    for (int i = 0; i < npts && n < (int)sizeof url; i++)
        n += snprintf(url + n, sizeof url - (size_t)n, "%s%s", i ? "," : "", pts[i].field);
    if (n >= (int)sizeof url) {
        fprintf(stderr, "weatherd: request URL too long\n");
        return -1;
    }
    struct body b = {.len = 0};
    b.buf[0] = '\0';
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK || status != 200) {
        fprintf(stderr, "weatherd: %s: %s (HTTP %ld)\n", base, rc != CURLE_OK ? curl_easy_strerror(rc) : "bad status",
                status);
        for (int i = 0; i < npts; i++)
            push(&pts[i], 0, BMS_Q_COMM);
        return -1;
    }
    int ok = 0;
    for (int i = 0; i < npts; i++) {
        double v;
        if (current_value(b.buf, pts[i].field, &v) == 0) {
            push(&pts[i], v, BMS_Q_OK);
            ok++;
            if (verbose)
                fprintf(stderr, "weatherd: %s = %g\n", pts[i].path, v);
        } else {
            push(&pts[i], 0, BMS_Q_COMM);
            fprintf(stderr, "weatherd: %s: no value for %s in the answer\n", pts[i].path, pts[i].field);
        }
    }
    return ok ? 0 : -1;
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char **argv)
{
    const char *points = NULL, *conns = NULL, *conn = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:k:n:v")) != -1) {
        switch (opt) {
        case 'c': points = optarg; break;
        case 'k': conns = optarg; break;
        case 'n': conn = optarg; break;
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
        fprintf(stderr, "weatherd: no open-meteo points for connection %s\n", conn);
        return 1;
    }
    if (!kv_get(kv, "latitude", lat, sizeof lat) || !kv_get(kv, "longitude", lon, sizeof lon)) {
        fprintf(stderr, "weatherd: connection %s needs latitude= and longitude=\n", conn);
        return 1;
    }
    if (!kv_get(kv, "url", base, sizeof base))
        snprintf(base, sizeof base, "%s", DEFAULT_URL);

    if (curl_global_init(CURL_GLOBAL_DEFAULT)) {
        fprintf(stderr, "weatherd: curl_global_init failed\n");
        return 1;
    }
    CURL *c = curl_easy_init();
    if (!c)
        return 1;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    if (access("/etc/ssl/certs", R_OK) == 0)
        curl_easy_setopt(c, CURLOPT_CAPATH, "/etc/ssl/certs");
    if (kv_get(kv, "proxy", proxy, sizeof proxy))
        curl_easy_setopt(c, CURLOPT_PROXY, proxy);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    fprintf(stderr, "weatherd: %d points for %s,%s every %u s\n", npts, lat, lon, poll_ms / 1000);

    while (!stop) {
        unsigned wait = poll_once(c, base, lat, lon) == 0 ? poll_ms : RETRY_MS;
        for (unsigned waited = 0; waited < wait && !stop; waited += 1000)
            sleep(1);
    }
    curl_easy_cleanup(c);
    curl_global_cleanup();
    return 0;

usage:
    fprintf(stderr, "usage: weatherd -c points.conf -k connections.conf -n <connection> [-v]\n");
    return 2;
}
