/*
 * ttsd - LoRaWAN sensors through The Things Stack: subscribes to an application's uplinks over MQTT with TLS and
 * feeds bmsd over devctl.
 *
 * The network server (The Things Stack; The Things Network's community edition, or a private one) receives the
 * sensors' radio messages through any LoRaWAN gateway in range, decrypts them and decodes the payload with the
 * application's payload formatter. ttsd connects out to its MQTT server, subscribes to
 * v3/<application>/devices/<device>/up for every device in points.conf and hands each named field of the uplink's
 * decoded_payload to bmsd, with the time the network server received it. Points go stale (bmsd) after 3 x poll-ms
 * without an uplink; when the connection drops, libmosquitto reconnects with back-off.
 *
 * points.conf: protocol lorawan, connection = -n, locator = <device id>/<field of decoded_payload> (flat fields:
 *              numbers, or true/false for Boolean points).
 * connections.conf: host=au1.cloud.thethings.network port=8883 application=<app id>@<tenant, ttn for TTN>
 *                   key-file=<API key with "Read application traffic" only, mode 600> [capath=/etc/ssl/certs]
 * Uplinks marked "simulated" (sent from the console) are accepted and counted; the log says so.
 *
 * usage: ttsd -c points.conf -k connections.conf -n <connection> [-v]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/slog2.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <mosquitto.h>

#include "bms.h"

#define MAX_POINTS 32
#define MAX_DEVICES 16
#define MAX_MSG 65536

struct tpoint {
    char path[64];
    char device[40];
    char field[48];
    int is_bool, fd;
};

struct device {
    char id[40];
    char topic[160];
    unsigned long uplinks, simulated;
};

static struct tpoint pts[MAX_POINTS];
static int npts;
static struct device devs[MAX_DEVICES];
static int ndevs;
static char application[96];
static int verbose;
static volatile sig_atomic_t stop;

static slog2_buffer_t logbuf;
static int have_slog;

static void logf_(int severity, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (have_slog)
        slog2c(logbuf, 0, (uint8_t)severity, line);
    fprintf(stderr, "ttsd: %s\n", line);
}

static void log_open(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers = 1;
    cfg.buffer_set_name = "ttsd";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "ttsd";
    cfg.buffer_config[0].num_pages = 2;
    have_slog = slog2_register(&cfg, &logbuf, 0) == 0;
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

static int load_points(const char *file, const char *conn)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "ttsd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *col[13];
        if (split_tabs(line, col, 13) != 13 || strcmp(col[2], "lorawan") || strcmp(col[3], conn))
            continue;
        struct tpoint *p = &pts[npts];
        char *slash = strchr(col[5], '/');
        if (!slash) {
            fprintf(stderr, "ttsd: %s: locator %s is not <device>/<field>\n", col[0], col[5]);
            fclose(f);
            return -1;
        }
        *slash = '\0';
        snprintf(p->path, sizeof p->path, "%s", col[0]);
        snprintf(p->device, sizeof p->device, "%s", col[5]);
        snprintf(p->field, sizeof p->field, "%s", slash + 1);
        p->is_bool = !strcmp(col[1], "bool");
        int known = 0;
        for (int i = 0; i < ndevs; i++)
            known |= !strcmp(devs[i].id, p->device);
        if (!known) {
            if (ndevs == MAX_DEVICES) {
                fprintf(stderr, "ttsd: more than %d devices\n", MAX_DEVICES);
                fclose(f);
                return -1;
            }
            snprintf(devs[ndevs++].id, sizeof devs[0].id, "%s", p->device);
        }
        char path[160];
        snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, p->path);
        if ((p->fd = open(path, O_RDONLY)) == -1) {
            fprintf(stderr, "ttsd: %s: %s (is bmsd running?)\n", path, strerror(errno));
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
        fprintf(stderr, "ttsd: %s: %s\n", file, strerror(errno));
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
        fprintf(stderr, "ttsd: connection %s not in %s\n", conn, file);
    return found;
}

static const char *kv_get(const char *kv, const char *k, char *buf, size_t n)
{
    char pat[64];
    snprintf(pat, sizeof pat, " %s=", k);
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

/* --- a small JSON reader: enough to walk objects and find a member, skipping everything else --- */

static const char *ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        p++;
    return p;
}

static const char *skip_string(const char *p)       /* p at the opening quote; returns past the closing one */
{
    for (p++; *p; p++) {
        if (*p == '\\') {
            if (!*++p)
                return NULL;
        } else if (*p == '"') {
            return p + 1;
        }
    }
    return NULL;
}

static const char *skip_value(const char *p, int depth)
{
    p = ws(p);
    if (depth > 32)
        return NULL;
    if (*p == '"')
        return skip_string(p);
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        p = ws(p + 1);
        if (*p == close)
            return p + 1;
        for (;;) {
            if (close == '}') {
                if (*p != '"' || !(p = skip_string(p)))
                    return NULL;
                p = ws(p);
                if (*p++ != ':')
                    return NULL;
            }
            if (!(p = skip_value(p, depth + 1)))
                return NULL;
            p = ws(p);
            if (*p == ',') {
                p = ws(p + 1);
                continue;
            }
            return *p == close ? p + 1 : NULL;
        }
    }
    /* number, true, false, null */
    const char *s = p;
    while (*p && !strchr(",}] \t\r\n", *p))
        p++;
    return p > s ? p : NULL;
}

/* the value of member <key> of the object at obj ('{'), or NULL */
static const char *member(const char *obj, const char *key)
{
    if (!obj || *(obj = ws(obj)) != '{')
        return NULL;
    const char *p = ws(obj + 1);
    size_t klen = strlen(key);
    while (*p == '"') {
        const char *k = p + 1, *end = skip_string(p);
        if (!end)
            return NULL;
        int match = (size_t)(end - 1 - k) == klen && !memcmp(k, key, klen);
        p = ws(end);
        if (*p++ != ':')
            return NULL;
        p = ws(p);
        if (match)
            return p;
        if (!(p = skip_value(p, 1)))
            return NULL;
        p = ws(p);
        if (*p != ',')
            return NULL;
        p = ws(p + 1);
    }
    return NULL;
}

/* days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil) */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* "2026-11-12T07:15:58.984396504Z" -> seconds and nanoseconds (UTC) */
static int parse_time(const char *v, int64_t *sec, int32_t *nsec)
{
    int Y, M, D, h, mi, s, n = 0;
    if (!v || *v != '"' || sscanf(v + 1, "%4d-%2d-%2dT%2d:%2d:%2d%n", &Y, &M, &D, &h, &mi, &s, &n) != 6 ||
        M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || mi > 59 || s > 60)
        return -1;
    const char *p = v + 1 + n;
    long ns = 0;
    if (*p == '.') {
        int digits = 0;
        for (p++; *p >= '0' && *p <= '9'; p++)
            if (digits++ < 9)
                ns = ns * 10 + (*p - '0');
        while (digits++ < 9)
            ns *= 10;
    }
    if (*p != 'Z')
        return -1;
    *sec = days_from_civil(Y, M, D) * 86400 + h * 3600 + mi * 60 + s;
    *nsec = (int32_t)ns;
    return 0;
}

static void on_uplink(struct device *d, const char *json)
{
    const char *up = member(json, "uplink_message");
    const char *dp = member(up, "decoded_payload");
    if (!dp) {
        logf_(SLOG2_WARNING, "%s: uplink without decoded_payload (no payload formatter, or it failed)", d->id);
        return;
    }
    /* the network server's receive time; the application server's if that is missing */
    int64_t sec;
    int32_t nsec;
    if (parse_time(member(up, "received_at"), &sec, &nsec) && parse_time(member(json, "received_at"), &sec, &nsec)) {
        logf_(SLOG2_WARNING, "%s: uplink without a readable received_at, ignored", d->id);
        return;
    }
    const char *sim = member(json, "simulated");
    int simulated = sim && !strncmp(sim, "true", 4);
    d->uplinks++;
    if (simulated && d->simulated++ == 0)
        logf_(SLOG2_INFO, "%s: uplinks are simulated (sent from the console), accepted", d->id);
    for (int i = 0; i < npts; i++) {
        struct tpoint *p = &pts[i];
        if (strcmp(p->device, d->id))
            continue;
        const char *v = member(dp, p->field);
        if (!v)
            continue;               /* this uplink does not carry the field */
        struct bms_update_at u = {.quality = BMS_Q_OK, .ts_sec = sec, .ts_nsec = nsec};
        if (!strncmp(v, "true", 4) || !strncmp(v, "false", 5)) {
            if (!p->is_bool)
                continue;
            u.value = *v == 't';
        } else {
            char *end;
            u.value = strtod(v, &end);
            if (end == v || !isfinite(u.value) || (p->is_bool && u.value != 0 && u.value != 1)) {
                logf_(SLOG2_WARNING, "%s: field %s is not a %s", d->id, p->field, p->is_bool ? "Boolean" : "number");
                continue;
            }
        }
        int rc = devctl(p->fd, DCMD_BMS_UPDATE_AT, &u, sizeof u, NULL);
        if (rc != EOK)
            fprintf(stderr, "ttsd: update %s: %s\n", p->path, strerror(rc));
        else if (verbose)
            fprintf(stderr, "ttsd: %s = %g%s\n", p->path, u.value, simulated ? " (simulated)" : "");
    }
}

static void on_connect(struct mosquitto *m, void *obj, int rc)
{
    (void)obj;
    if (rc) {
        logf_(SLOG2_ERROR, "connect refused: %s", mosquitto_connack_string(rc));
        return;
    }
    for (int i = 0; i < ndevs; i++)
        mosquitto_subscribe(m, NULL, devs[i].topic, 0);
    logf_(SLOG2_INFO, "connected, %d device(s) subscribed", ndevs);
}

static void on_disconnect(struct mosquitto *m, void *obj, int rc)
{
    (void)m;
    (void)obj;
    if (rc)
        logf_(SLOG2_WARNING, "disconnected (%s), reconnecting", mosquitto_strerror(rc));
}

static void on_message(struct mosquitto *m, void *obj, const struct mosquitto_message *msg)
{
    (void)m;
    (void)obj;
    for (int i = 0; i < ndevs; i++) {
        if (strcmp(msg->topic, devs[i].topic))
            continue;
        if (msg->payloadlen <= 0 || msg->payloadlen > MAX_MSG) {
            logf_(SLOG2_WARNING, "%s: uplink of %d bytes ignored", devs[i].id, msg->payloadlen);
            return;
        }
        char *json = malloc((size_t)msg->payloadlen + 1);
        if (!json)
            return;
        memcpy(json, msg->payload, (size_t)msg->payloadlen);
        json[msg->payloadlen] = '\0';
        on_uplink(&devs[i], json);
        free(json);
        return;
    }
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

    char kv[512], host[128], port_s[8], keyfile[160], capath[160];
    if (load_connection(conns, conn, kv, sizeof kv) || load_points(points, conn) < 0)
        return 1;
    if (!npts) {
        fprintf(stderr, "ttsd: no lorawan points for connection %s\n", conn);
        return 1;
    }
    if (!kv_get(kv, "host", host, sizeof host) || !kv_get(kv, "application", application, sizeof application) ||
        !kv_get(kv, "key-file", keyfile, sizeof keyfile)) {
        fprintf(stderr, "ttsd: connection %s needs host=, application= and key-file=\n", conn);
        return 1;
    }
    int port = kv_get(kv, "port", port_s, sizeof port_s) ? atoi(port_s) : 8883;
    if (!kv_get(kv, "capath", capath, sizeof capath))
        snprintf(capath, sizeof capath, "/etc/ssl/certs");
    for (int i = 0; i < ndevs; i++)
        snprintf(devs[i].topic, sizeof devs[i].topic, "v3/%.95s/devices/%.39s/up", application, devs[i].id);

    /* the API key lives in its own file (mode 0600), never in the generated configuration */
    struct stat st;
    char key[160] = "";
    FILE *kf = fopen(keyfile, "r");
    if (!kf || fstat(fileno(kf), &st) || (st.st_mode & 077) || !fgets(key, sizeof key, kf)) {
        fprintf(stderr, "ttsd: key %s: missing, unreadable or readable by others (chmod 600)\n", keyfile);
        if (kf)
            fclose(kf);
        return 1;
    }
    fclose(kf);
    key[strcspn(key, "\r\n")] = '\0';

    log_open();
    mosquitto_lib_init();
    struct mosquitto *m = mosquitto_new(NULL, true, NULL);
    if (!m) {
        perror("ttsd: mosquitto_new");
        return 1;
    }
    mosquitto_username_pw_set(m, application, key);
    memset(key, 0, sizeof key);
    /* TLS with the server's certificate checked against the system's CAs (and its host name) */
    int rc = mosquitto_tls_set(m, NULL, capath, NULL, NULL, NULL);
    if (rc == MOSQ_ERR_SUCCESS)
        rc = mosquitto_tls_opts_set(m, 1, "tlsv1.2", NULL);
    if (rc != MOSQ_ERR_SUCCESS) {
        fprintf(stderr, "ttsd: TLS setup: %s\n", mosquitto_strerror(rc));
        return 1;
    }
    mosquitto_connect_callback_set(m, on_connect);
    mosquitto_disconnect_callback_set(m, on_disconnect);
    mosquitto_message_callback_set(m, on_message);
    mosquitto_reconnect_delay_set(m, 2, 120, true);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    logf_(SLOG2_INFO, "%d points from %d device(s), %s:%d, application %s", npts, ndevs, host, port, application);

    /* libmosquitto only reconnects a connection that was set up once: retry the first connect here (no
       network yet at boot, the internet down) */
    for (int tries = 0; !stop; tries++) {
        rc = mosquitto_connect(m, host, port, 60);
        if (rc == MOSQ_ERR_SUCCESS)
            break;
        if (tries % 20 == 0)
            logf_(SLOG2_WARNING, "connect %s:%d: %s (retrying every 15 s)", host, port, mosquitto_strerror(rc));
        for (int w = 0; w < 15 && !stop; w++)
            sleep(1);
    }
    mosquitto_loop_start(m);
    time_t last_stats = time(NULL);
    while (!stop) {
        sleep(1);
        if (time(NULL) - last_stats >= 3600) {
            last_stats = time(NULL);
            for (int i = 0; i < ndevs; i++)
                logf_(SLOG2_INFO, "%s: %lu uplinks (%lu simulated)", devs[i].id, devs[i].uplinks, devs[i].simulated);
        }
    }
    mosquitto_disconnect(m);
    mosquitto_loop_stop(m, false);
    mosquitto_destroy(m);
    mosquitto_lib_cleanup();
    return 0;

usage:
    fprintf(stderr, "usage: ttsd -c points.conf -k connections.conf -n <connection> [-v]\n");
    return 2;
}
