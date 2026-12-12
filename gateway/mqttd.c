/*
 * mqttd - publishes /dev/bms points to MQTT and turns MQTT commands into /dev/bms writes.
 *
 * Reads mqtt.conf (point path, state topic, command topic), ha-discovery.conf (Home Assistant discovery
 * messages) and the "mqtt" entry of connections.conf (broker, site name, command priority), all generated
 * by tools/pointgen. Each point is published as retained JSON when it changes (and at least every
 * 60 s):  {"value":15.2,"quality":"ok","time":"2026-11-07T10:00:00Z","command":{"value":16,"priority":8}}
 * A point with no value yet is published as {"value":null,"quality":"uninitialized","time":..} with the time
 * mqttd first found it so.
 * A message to a command topic ("21.5", "ON"/"OFF", or "null" to release) is written to the point's
 * /dev/bms path at the configured priority (default 10, below operator writes at 8), so the usual
 * permission and range checks of bmsd apply. A last-will message marks the gateway offline.
 * Points with protocol "mqtt" are fed from outside: mqttd subscribes to the point's topic (its locator, e.g.
 * ext/<site>/grid/sa1-price) and passes {"value":..,"time":"YYYY-MM-DDTHH:MM:SSZ"} to bmsd with the source's
 * time (DCMD_BMS_UPDATE_AT), so a replayed retained message cannot look fresh.
 *
 * usage: mqttd -m mqtt.conf -d ha-discovery.conf -k connections.conf [-v]
 *   broker login: user=<name> password-file=<file> in the mqtt entry of connections.conf
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <mosquitto.h>

#include "bms.h"

#define MAX_POINTS 256

struct mpoint {
    char path[96];
    char state[160];
    char command[160];
    char feed[96];          /* points fed over MQTT (protocol mqtt): the topic their values arrive on */
    int fd;
    int is_bool;
    uint32_t last_seq;
    int last_quality;
    int last_cmd_priority;
    double last_cmd_value;
    time_t last_pub;
    time_t uninit_since;    /* when mqttd first found the point without a value (0 while it has one) */
    int published;
};

static struct mpoint pts[MAX_POINTS];
static int npts;
static int verbose;
static volatile sig_atomic_t stop;
static volatile int connected;
static char site[64] = "demo-plant";
static int cmd_priority = 10;
static char status_topic[160];
static char discovery_file[256];
static char mqtt_user[64];
static char mqtt_password_file[256];
static pthread_mutex_t pub_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *quality_name(int q)
{
    static const char *names[] = {"uninitialized", "ok", "stale", "comm-failure", "out-of-range", "invalid"};
    return (q >= 0 && q <= BMS_Q_INVALID) ? names[q] : "unknown";
}

static int load_mqtt_conf(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "mqttd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *save, *a = strtok_r(line, "\t\n", &save), *b = strtok_r(NULL, "\t\n", &save),
                    *c = strtok_r(NULL, "\t\n", &save);
        if (!a || !b || !c)
            continue;
        struct mpoint *p = &pts[npts];
        memset(p, 0, sizeof *p);
        snprintf(p->path, sizeof p->path, "%s", a);
        snprintf(p->state, sizeof p->state, "%s", b);
        snprintf(p->command, sizeof p->command, "%s", strcmp(c, "-") ? c : "");
        char path[160];
        snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, p->path);
        if ((p->fd = open(path, O_RDONLY)) == -1) {
            fprintf(stderr, "mqttd: %s: %s (is bmsd running?)\n", path, strerror(errno));
            fclose(f);
            return -1;
        }
        struct bms_info info;
        if (devctl(p->fd, DCMD_BMS_INFO, &info, sizeof info, NULL) == EOK) {
            p->is_bool = info.is_bool;
            if (!strcmp(info.protocol, "mqtt"))
                snprintf(p->feed, sizeof p->feed, "%s", info.locator);   /* the source topic */
        }
        p->last_quality = -1;
        npts++;
    }
    fclose(f);
    return npts;
}

static int load_broker(const char *file, char *host, size_t hl, int *port)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "mqttd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    int found = -1;
    snprintf(host, hl, "127.0.0.1");
    *port = 1883;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (line[0] == '#' || !tab)
            continue;
        *tab = '\0';
        if (strcmp(line, "mqtt"))
            continue;
        found = 0;
        char *save, *kv = strtok_r(tab + 1, " \n", &save);
        for (; kv; kv = strtok_r(NULL, " \n", &save)) {
            if (!strncmp(kv, "host=", 5)) snprintf(host, hl, "%s", kv + 5);
            else if (!strncmp(kv, "port=", 5)) *port = atoi(kv + 5);
            else if (!strncmp(kv, "site=", 5)) snprintf(site, sizeof site, "%s", kv + 5);
            else if (!strncmp(kv, "command-priority=", 17)) cmd_priority = atoi(kv + 17);
            else if (!strncmp(kv, "user=", 5)) snprintf(mqtt_user, sizeof mqtt_user, "%s", kv + 5);
            else if (!strncmp(kv, "password-file=", 14)) snprintf(mqtt_password_file, sizeof mqtt_password_file, "%s", kv + 14);
        }
    }
    fclose(f);
    if (found)
        fprintf(stderr, "mqttd: no mqtt entry in %s, using %s:%d\n", file, host, *port);
    return 0;
}

static void publish(struct mosquitto *m, const char *topic, const char *payload, int retain)
{
    pthread_mutex_lock(&pub_lock);
    int rc = mosquitto_publish(m, NULL, topic, (int)strlen(payload), payload, 1, retain);
    pthread_mutex_unlock(&pub_lock);
    if (rc != MOSQ_ERR_SUCCESS && verbose)
        fprintf(stderr, "mqttd: publish %s: %s\n", topic, mosquitto_strerror(rc));
}

static void publish_discovery(struct mosquitto *m)
{
    FILE *f = fopen(discovery_file, "r");
    if (!f) {
        fprintf(stderr, "mqttd: %s: %s\n", discovery_file, strerror(errno));
        return;
    }
    static char line[8192];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t'), *nl = strchr(line, '\n');
        if (line[0] == '#' || !tab)
            continue;
        if (nl)
            *nl = '\0';
        *tab = '\0';
        publish(m, line, tab + 1, 1);
        n++;
    }
    fclose(f);
    /* the gateway itself: a connectivity entity, so the points' via_device has a parent */
    char topic[192], payload[768];
    snprintf(topic, sizeof topic, "homeassistant/binary_sensor/%s-gateway-online/config", site);
    snprintf(payload, sizeof payload,
             "{\"name\":\"Gateway online\",\"unique_id\":\"%s-gateway-online\",\"state_topic\":\"%s\","
             "\"payload_on\":\"online\",\"payload_off\":\"offline\",\"device_class\":\"connectivity\","
             "\"device\":{\"identifiers\":[\"%s-gateway\"],\"name\":\"QNX building gateway\","
             "\"manufacturer\":\"open source\",\"model\":\"QNX 8.0 on Raspberry Pi 4\"}}",
             site, status_topic, site);
    publish(m, topic, payload, 1);
    if (verbose)
        fprintf(stderr, "mqttd: published %d discovery messages\n", n + 1);
}

static void on_connect(struct mosquitto *m, void *obj, int rc)
{
    (void)obj;
    if (rc) {
        fprintf(stderr, "mqttd: connect refused: %s\n", mosquitto_connack_string(rc));
        return;
    }
    fprintf(stderr, "mqttd: connected\n");
    publish(m, status_topic, "online", 1);
    publish_discovery(m);
    for (int i = 0; i < npts; i++) {
        if (pts[i].command[0])
            mosquitto_subscribe(m, NULL, pts[i].command, 1);
        if (pts[i].feed[0])
            mosquitto_subscribe(m, NULL, pts[i].feed, 1);
        pts[i].published = 0;           /* re-publish every state after a reconnect */
    }
    connected = 1;
}

static void on_disconnect(struct mosquitto *m, void *obj, int rc)
{
    (void)m;
    (void)obj;
    connected = 0;
    fprintf(stderr, "mqttd: disconnected (%d)\n", rc);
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

/*
 * A feed message: {"value":<number|true|false|null>,"time":"YYYY-MM-DDTHH:MM:SSZ"} (UTC, as the host-side
 * pipeline writes it). The value goes to bmsd with that time; null means the source has no value for that
 * time (comm-failure). Anything else is refused: the pipeline does the conversion, not the gateway.
 */
static int parse_feed(const char *s, int is_bool, struct bms_update_at *u)
{
    const char *v = strstr(s, "\"value\":"), *t = strstr(s, "\"time\":\"");
    if (!v || !t)
        return -1;
    v += 8;
    while (*v == ' ')
        v++;
    u->quality = BMS_Q_OK;
    if (!strncmp(v, "null", 4)) {
        u->value = 0;
        u->quality = BMS_Q_COMM;
    } else if (!strncmp(v, "true", 4) || !strncmp(v, "false", 5)) {
        if (!is_bool)
            return -1;
        u->value = *v == 't';
    } else {
        char *end;
        u->value = strtod(v, &end);
        if (end == v || !isfinite(u->value) || (*end != ',' && *end != '}' && *end != ' '))
            return -1;
        if (is_bool && u->value != 0 && u->value != 1)
            return -1;
    }
    int Y, M, D, h, mi, sec, n = 0;
    if (sscanf(t + 8, "%4d-%2d-%2dT%2d:%2d:%2dZ\"%n", &Y, &M, &D, &h, &mi, &sec, &n) != 6 || n != 21 ||
        M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || mi > 59 || sec > 60)
        return -1;
    u->ts_sec = days_from_civil(Y, M, D) * 86400 + h * 3600 + mi * 60 + sec;
    u->ts_nsec = 0;
    return 0;
}

static void on_feed(struct mpoint *p, const struct mosquitto_message *msg)
{
    char in[256];
    struct bms_update_at u;
    if (msg->payloadlen <= 0 || msg->payloadlen >= (int)sizeof in) {
        fprintf(stderr, "mqttd: feed %s: payload of %d bytes refused\n", msg->topic, msg->payloadlen);
        return;
    }
    memcpy(in, msg->payload, (size_t)msg->payloadlen);
    in[msg->payloadlen] = '\0';
    if (parse_feed(in, p->is_bool, &u)) {
        fprintf(stderr, "mqttd: feed %s: not {\"value\":..,\"time\":\"YYYY-MM-DDTHH:MM:SSZ\"}: %.80s\n", msg->topic, in);
        return;
    }
    int rc = devctl(p->fd, DCMD_BMS_UPDATE_AT, &u, sizeof u, NULL);
    if (rc != EOK)
        fprintf(stderr, "mqttd: feed %s -> %s: %s\n", msg->topic, p->path, strerror(rc));
    else if (verbose)
        fprintf(stderr, "mqttd: feed %s = %s\n", p->path, in);
}

/* MQTT command -> "<value>@<priority>" written to /dev/bms/<path>; feed topic -> value with its time */
static void on_message(struct mosquitto *m, void *obj, const struct mosquitto_message *msg)
{
    (void)m;
    (void)obj;
    for (int i = 0; i < npts; i++) {
        struct mpoint *p = &pts[i];
        if (p->feed[0] && !strcmp(msg->topic, p->feed)) {
            on_feed(p, msg);
            return;
        }
        if (!p->command[0] || strcmp(msg->topic, p->command))
            continue;
        char in[64], out[96];
        int len = msg->payloadlen < (int)sizeof in - 1 ? msg->payloadlen : (int)sizeof in - 1;
        memcpy(in, msg->payload, (size_t)len);
        in[len] = '\0';
        const char *v = in;
        if (!strcasecmp(in, "ON")) v = "true";
        else if (!strcasecmp(in, "OFF")) v = "false";
        snprintf(out, sizeof out, "%s@%d#mqtt", v, cmd_priority);
        char path[160];
        snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, p->path);
        int fd = open(path, O_WRONLY);
        if (fd == -1 || write(fd, out, strlen(out)) != (ssize_t)strlen(out))
            fprintf(stderr, "mqttd: command %s = %s: %s\n", p->path, out, strerror(errno));
        else if (verbose)
            fprintf(stderr, "mqttd: command %s = %s\n", p->path, out);
        if (fd != -1)
            close(fd);
        return;
    }
}

static void poll_points(struct mosquitto *m)
{
    time_t now = time(NULL);
    for (int i = 0; i < npts; i++) {
        struct mpoint *p = &pts[i];
        struct bms_value v;
        if (devctl(p->fd, DCMD_BMS_READ, &v, sizeof v, NULL) != EOK)
            continue;
        if (p->published && v.update_seq == p->last_seq && v.quality == p->last_quality &&
            v.cmd_priority == p->last_cmd_priority && v.cmd_value == p->last_cmd_value && now - p->last_pub < 60)
            continue;
        /* A point with no value yet (after a restart, a LoRaWAN sensor waiting for its next uplink) is published
         * as {"value":null,"quality":"uninitialized"}, so subscribers and the history store drop the state from
         * before the restart. bmsd has no time for it (ts_sec 0), so the time is when mqttd first found it so;
         * the repeats keep that time, which the history store keeps as one row. */
        time_t t = (time_t)v.ts_sec;
        if (v.quality == BMS_Q_UNINIT) {
            if (!p->uninit_since)
                p->uninit_since = now;
            t = p->uninit_since;
        } else {
            p->uninit_since = 0;
        }
        char payload[384], val[48], ts[32], cmd[96] = "";
        if (v.quality == BMS_Q_UNINIT)
            snprintf(val, sizeof val, "null");
        else if (p->is_bool)
            snprintf(val, sizeof val, "%s", v.value != 0 ? "true" : "false");
        else if (isfinite(v.value))
            snprintf(val, sizeof val, "%.6g", v.value);
        else
            snprintf(val, sizeof val, "null");
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
        if (v.cmd_priority > 0) {
            if (p->is_bool)
                snprintf(cmd, sizeof cmd, ",\"command\":{\"value\":%s,\"priority\":%d}",
                         v.cmd_value != 0 ? "true" : "false", v.cmd_priority);
            else
                snprintf(cmd, sizeof cmd, ",\"command\":{\"value\":%.6g,\"priority\":%d}", v.cmd_value, v.cmd_priority);
        }
        snprintf(payload, sizeof payload, "{\"value\":%s,\"quality\":\"%s\",\"time\":\"%s\"%s}", val,
                 quality_name(v.quality), ts, cmd);
        publish(m, p->state, payload, 1);
        p->published = 1;
        p->last_seq = v.update_seq;
        p->last_quality = v.quality;
        p->last_cmd_priority = v.cmd_priority;
        p->last_cmd_value = v.cmd_value;
        p->last_pub = now;
    }
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char **argv)
{
    const char *mconf = NULL, *kconf = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "m:d:k:v")) != -1) {
        switch (opt) {
        case 'm': mconf = optarg; break;
        case 'd': snprintf(discovery_file, sizeof discovery_file, "%s", optarg); break;
        case 'k': kconf = optarg; break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (!mconf || !kconf || !discovery_file[0])
        goto usage;
    char host[128];
    int port;
    if (load_broker(kconf, host, sizeof host, &port) || load_mqtt_conf(mconf) <= 0)
        return 1;
    snprintf(status_topic, sizeof status_topic, "bms/%s/gateway/status", site);

    mosquitto_lib_init();
    char id[96];
    snprintf(id, sizeof id, "%s-qnx-gateway", site);
    struct mosquitto *m = mosquitto_new(id, true, NULL);
    if (!m) {
        perror("mqttd: mosquitto_new");
        return 1;
    }
    if (mqtt_user[0]) {
        /* the password lives in its own file (mode 0600), never in the generated configuration */
        char pw[128] = "";
        FILE *pf = mqtt_password_file[0] ? fopen(mqtt_password_file, "r") : NULL;
        if (!pf || !fgets(pw, sizeof pw, pf)) {
            fprintf(stderr, "mqttd: cannot read password file %s\n", mqtt_password_file);
            return 1;
        }
        fclose(pf);
        pw[strcspn(pw, "\r\n")] = '\0';
        mosquitto_username_pw_set(m, mqtt_user, pw);
        memset(pw, 0, sizeof pw);
    }
    mosquitto_will_set(m, status_topic, 7, "offline", 1, true);
    mosquitto_connect_callback_set(m, on_connect);
    mosquitto_disconnect_callback_set(m, on_disconnect);
    mosquitto_message_callback_set(m, on_message);
    mosquitto_reconnect_delay_set(m, 1, 30, true);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    fprintf(stderr, "mqttd: %d points, broker %s:%d, site %s, command priority %d\n", npts, host, port, site,
            cmd_priority);
    /* libmosquitto only reconnects a connection that was set up once; at boot the broker may not be
       listening yet, so retry the first connect here */
    for (int tries = 0; !stop; tries++) {
        int rc = mosquitto_connect(m, host, port, 30);
        if (rc == MOSQ_ERR_SUCCESS)
            break;
        if (tries % 10 == 0)
            fprintf(stderr, "mqttd: connect %s:%d: %s (retrying)\n", host, port, mosquitto_strerror(rc));
        sleep(1);
    }
    mosquitto_loop_start(m);

    while (!stop) {
        if (connected)
            poll_points(m);
        usleep(250000);
    }
    publish(m, status_topic, "offline", 1);
    mosquitto_disconnect(m);
    mosquitto_loop_stop(m, false);
    mosquitto_destroy(m);
    mosquitto_lib_cleanup();
    return 0;

usage:
    fprintf(stderr, "usage: mqttd -m mqtt.conf -d ha-discovery.conf -k connections.conf [-v]\n");
    return 2;
}
