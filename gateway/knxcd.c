/*
 * knxcd - KNXnet/IP routing client for one KNX IP network; feeds bmsd over devctl.
 *
 * Joins the KNXnet/IP routing multicast group (224.0.23.12, UDP 3671; KNX standard 03.08.05) on one interface and
 * exchanges cEMI L_Data frames (03.06.03) in ROUTING_INDICATION messages, the way KNX IP routers and KNX IP devices
 * do. Each point has a status group address its value comes from (GroupValueWrite or GroupValueResponse); a
 * writable point also has a group address its commands go to (GroupValueWrite when the point's priority-array result
 * changes). Status addresses are read (GroupValueRead) at start and at each point's poll interval, so a value that
 * stops coming goes stale. Datapoint types 1, 5, 7, 8, 9, 12, 13 and 14 (03.07.02).
 *
 * KNXnet/IP routing has no authentication or encryption: anyone on the network segment can send telegrams. Keep the
 * KNX IP network on its own VLAN. KNX IP Secure is not implemented.
 *
 * usage: knxcd -c points.conf -k connections.conf -n <connection> [-v]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <arpa/inet.h>
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "bms.h"

#define MAX_POINTS 64
#define KNX_PORT 3671
#define SEND_GAP_MS 20              /* at most 50 telegrams per second from us (routing flow control) */

struct kpoint {
    struct bms_info info;
    int fd;
    uint16_t status_ga, write_ga;
    int dpt_main, dpt_sub;
    uint64_t next_read;
    uint32_t written_seq;
    int have_written;
    int have_value;             /* a status telegram has arrived since start */
};

static struct kpoint pts[MAX_POINTS];
static int npts;
static int verbose;
static volatile sig_atomic_t stop;
static const char *conn;
static int sock = -1;
static struct sockaddr_in group_addr;
static uint16_t own_ia;
static uint64_t last_send;
static struct { uint64_t rx, tx, bad; } stats;

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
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

/* "main/middle/sub" -> 16-bit group address (5/3/8 bits) */
static int parse_ga(const char *s, uint16_t *ga)
{
    unsigned a, b, c;
    char end;
    if (sscanf(s, "%u/%u/%u%c", &a, &b, &c, &end) != 3 || a > 31 || b > 7 || c > 255)
        return -1;
    *ga = (uint16_t)(a << 11 | b << 8 | c);
    return 0;
}

/* "area.line.device" -> 16-bit individual address (4/4/8 bits) */
static int parse_ia(const char *s, uint16_t *ia)
{
    unsigned a, b, c;
    char end;
    if (sscanf(s, "%u.%u.%u%c", &a, &b, &c, &end) != 3 || a > 15 || b > 15 || c > 255)
        return -1;
    *ia = (uint16_t)(a << 12 | b << 8 | c);
    return 0;
}

static void ga_text(uint16_t ga, char *buf, size_t n)
{
    snprintf(buf, n, "%u/%u/%u", ga >> 11, (ga >> 8) & 7, ga & 0xff);
}

static int load_points(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "knxcd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#')
            continue;
        char *col[13];
        if (split_tabs(line, col, 13) != 13 || strcmp(col[2], "knx") || strcmp(col[3], conn))
            continue;
        if (npts == MAX_POINTS) {
            fprintf(stderr, "knxcd: more than %d points on %s\n", MAX_POINTS, conn);
            fclose(f);
            return -1;
        }
        struct kpoint *p = &pts[npts];
        memset(p, 0, sizeof *p);
        snprintf(p->info.path, sizeof p->info.path, "%s", col[0]);
        p->info.is_bool = !strcmp(col[1], "bool");
        snprintf(p->info.locator, sizeof p->info.locator, "%s", col[5]);
        snprintf(p->info.encoding, sizeof p->info.encoding, "%s", col[6]);
        p->info.writable = !strcmp(col[8], "rw");
        p->info.poll_ms = atoi(col[11]);
        char status[32] = "", write[32] = "";
        char *comma = strchr(col[5], ',');
        snprintf(status, sizeof status, "%.*s", comma ? (int)(comma - col[5]) : (int)strlen(col[5]), col[5]);
        if (comma)
            snprintf(write, sizeof write, "%s", comma + 1);
        if (parse_ga(status, &p->status_ga) || (p->info.writable && parse_ga(write, &p->write_ga)) ||
            sscanf(col[6], "%d.%d", &p->dpt_main, &p->dpt_sub) != 2) {
            fprintf(stderr, "knxcd: %s: bad group address %s or DPT %s\n", col[0], col[5], col[6]);
            fclose(f);
            return -1;
        }
        if (p->info.poll_ms < 1000)
            p->info.poll_ms = 1000;
        char path[160];
        snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, p->info.path);
        if ((p->fd = open(path, O_RDONLY)) == -1) {
            fprintf(stderr, "knxcd: %s: %s (is bmsd running?)\n", path, strerror(errno));
            fclose(f);
            return -1;
        }
        npts++;
    }
    fclose(f);
    return npts;
}

/* connections.conf: "<name>\tkey=value key=value ..." */
static int load_connection(const char *file, char *kv, size_t kvlen)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "knxcd: %s: %s\n", file, strerror(errno));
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
        fprintf(stderr, "knxcd: connection %s not in %s\n", conn, file);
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

static void push(struct kpoint *p, double v, int quality)
{
    struct bms_update u = {.value = v, .quality = quality};
    int rc = devctl(p->fd, DCMD_BMS_UPDATE, &u, sizeof u, NULL);
    if (rc != EOK)
        fprintf(stderr, "knxcd: update %s: %s\n", p->info.path, strerror(rc));
}

/* ---------- datapoint types (KNX 03.07.02) ---------- */

/* DPT 9: 2-byte float, value = 0.01 * M * 2^E, M 12-bit two's complement */
static int dpt9_encode(double v, uint8_t *out)
{
    double m = v * 100.0;
    int e = 0;
    while ((m < -2048.0 || m > 2047.0) && e < 15) {
        m /= 2.0;
        e++;
    }
    if (m < -2048.0 || m > 2047.0)
        return -1;
    int mi = (int)lround(m);
    if (mi > 2047)
        mi = 2047;
    unsigned u = (unsigned)mi & 0x0FFF;
    out[0] = (uint8_t)(((u >> 4) & 0x80) | (e << 3) | ((u >> 8) & 0x07));
    out[1] = (uint8_t)(u & 0xFF);
    return 2;
}

static double dpt9_decode(const uint8_t *d)
{
    int m = ((d[0] & 0x07) << 8) | d[1];
    if (d[0] & 0x80)
        m -= 2048;
    int e = (d[0] >> 3) & 0x0F;
    return 0.01 * m * (double)(1 << e);
}

/* data bytes for a value; 0 = fits in the 6 bits of the APCI octet (DPT 1), -1 = cannot encode */
static int encode(const struct kpoint *p, double v, uint8_t *out, uint8_t *small)
{
    union { float f; uint32_t u; } fl;
    long l;
    switch (p->dpt_main) {
    case 1:
        *small = v != 0;
        return 0;
    case 5:
        l = p->dpt_sub == 1 ? lround(v * 255.0 / 100.0) : lround(v);    /* 5.001 percent, else 0..255 */
        out[0] = (uint8_t)(l < 0 ? 0 : l > 255 ? 255 : l);
        return 1;
    case 7:
        l = lround(v);
        l = l < 0 ? 0 : l > 65535 ? 65535 : l;
        out[0] = (uint8_t)(l >> 8);
        out[1] = (uint8_t)l;
        return 2;
    case 8:
        l = lround(v);
        l = l < -32768 ? -32768 : l > 32767 ? 32767 : l;
        out[0] = (uint8_t)((uint16_t)l >> 8);
        out[1] = (uint8_t)l;
        return 2;
    case 9:
        return dpt9_encode(v, out);
    case 12:
    case 13: {
        double r = round(v);
        uint32_t u = p->dpt_main == 12 ? (uint32_t)(r < 0 ? 0 : r > 4294967295.0 ? 4294967295.0 : r)
                                       : (uint32_t)(int32_t)(r < -2147483648.0 ? -2147483648.0
                                                             : r > 2147483647.0 ? 2147483647.0 : r);
        out[0] = (uint8_t)(u >> 24); out[1] = (uint8_t)(u >> 16); out[2] = (uint8_t)(u >> 8); out[3] = (uint8_t)u;
        return 4;
    }
    case 14:
        fl.f = (float)v;
        out[0] = (uint8_t)(fl.u >> 24); out[1] = (uint8_t)(fl.u >> 16);
        out[2] = (uint8_t)(fl.u >> 8); out[3] = (uint8_t)fl.u;
        return 4;
    }
    return -1;
}

/* value from a telegram's data; -1 when the length does not fit the DPT */
static int decode(const struct kpoint *p, uint8_t small, const uint8_t *d, int n, double *v)
{
    union { float f; uint32_t u; } fl;
    switch (p->dpt_main) {
    case 1:
        if (n != 0) return -1;
        *v = small & 1;
        return 0;
    case 5:
        if (n != 1) return -1;
        *v = p->dpt_sub == 1 ? d[0] * 100.0 / 255.0 : d[0];
        return 0;
    case 7:
        if (n != 2) return -1;
        *v = (d[0] << 8) | d[1];
        return 0;
    case 8:
        if (n != 2) return -1;
        *v = (int16_t)((d[0] << 8) | d[1]);
        return 0;
    case 9:
        if (n != 2) return -1;
        *v = dpt9_decode(d);
        return d[0] == 0x7F && d[1] == 0xFF ? -1 : 0;      /* 7FFF: invalid data */
    case 12:
    case 13: {
        if (n != 4) return -1;
        uint32_t u = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
        *v = p->dpt_main == 12 ? (double)u : (double)(int32_t)u;
        return 0;
    }
    case 14:
        if (n != 4) return -1;
        fl.u = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
        *v = fl.f;
        return isfinite(*v) ? 0 : -1;
    }
    return -1;
}

/* ---------- KNXnet/IP routing (03.08.05) and cEMI (03.06.03) ---------- */

#define APCI_READ 0x000
#define APCI_RESPONSE 0x040
#define APCI_WRITE 0x080

/* ROUTING_INDICATION with one cEMI L_Data.ind to a group address */
static int send_group(uint16_t ga, unsigned apci, uint8_t small, const uint8_t *data, int n)
{
    uint8_t f[32];
    int len = 6 + 10 + 1 + n;
    f[0] = 0x06; f[1] = 0x10;                   /* header length, protocol version 1.0 */
    f[2] = 0x05; f[3] = 0x30;                   /* ROUTING_INDICATION */
    f[4] = (uint8_t)(len >> 8); f[5] = (uint8_t)len;
    f[6] = 0x29;                                /* L_Data.ind */
    f[7] = 0x00;                                /* no additional information */
    f[8] = 0xBC;                                /* standard frame, no repeat, broadcast, low priority */
    f[9] = 0xE0;                                /* group address, hop count 6 */
    f[10] = (uint8_t)(own_ia >> 8); f[11] = (uint8_t)own_ia;
    f[12] = (uint8_t)(ga >> 8); f[13] = (uint8_t)ga;
    f[14] = (uint8_t)(1 + n);                   /* length of the TPDU after the TPCI octet */
    f[15] = (uint8_t)((apci >> 8) & 0x03);      /* TPCI: unnumbered data, APCI high bits */
    f[16] = (uint8_t)((apci & 0xC0) | (n ? 0 : (small & 0x3F)));
    if (n)
        memcpy(f + 17, data, (size_t)n);
    uint64_t t = now_ms();
    if (t - last_send < SEND_GAP_MS)
        usleep((useconds_t)((SEND_GAP_MS - (t - last_send)) * 1000));
    last_send = now_ms();
    if (sendto(sock, f, (size_t)len, 0, (struct sockaddr *)&group_addr, sizeof group_addr) != len) {
        fprintf(stderr, "knxcd: send: %s\n", strerror(errno));
        return -1;
    }
    stats.tx++;
    return 0;
}

static void handle(const uint8_t *f, ssize_t len)
{
    /* header, ROUTING_INDICATION only (ROUTING_BUSY / ROUTING_LOST_MESSAGE are just counted) */
    if (len < 6 || f[0] != 0x06 || f[1] != 0x10 || ((f[4] << 8) | f[5]) != len) {
        stats.bad++;
        return;
    }
    if (f[2] != 0x05 || f[3] != 0x30)
        return;
    const uint8_t *c = f + 6;
    ssize_t cl = len - 6;
    if (cl < 2 || (c[0] != 0x29 && c[0] != 0x11) || cl < 2 + c[1] + 8) {
        stats.bad++;
        return;
    }
    c += 2 + c[1];                              /* skip additional information */
    cl -= 2 + (f[6 + 1]);
    uint8_t ctrl2 = c[1];
    uint16_t src = (uint16_t)(c[2] << 8 | c[3]), dst = (uint16_t)(c[4] << 8 | c[5]);
    int npdu = c[6];
    if (!(ctrl2 & 0x80) || src == own_ia || cl < 7 + 1 + npdu || npdu < 1)
        return;                                 /* not to a group address, our own, or truncated */
    stats.rx++;
    const uint8_t *t = c + 7;
    unsigned apci = ((t[0] & 0x03) << 8) | (t[1] & 0xC0);
    if (apci != APCI_WRITE && apci != APCI_RESPONSE)
        return;
    uint8_t small = t[1] & 0x3F;
    const uint8_t *data = t + 2;
    int n = npdu - 1;
    for (int i = 0; i < npts; i++) {
        struct kpoint *p = &pts[i];
        if (p->status_ga != dst)
            continue;
        double v;
        if (decode(p, small, data, n, &v)) {
            char g[16];
            ga_text(dst, g, sizeof g);
            fprintf(stderr, "knxcd: %s: telegram to %s does not fit DPT %d.%03d (%d data bytes)\n", p->info.path, g,
                    p->dpt_main, p->dpt_sub, n);
            continue;
        }
        push(p, v, BMS_Q_OK);
        p->have_value = 1;
        p->next_read = now_ms() + (uint64_t)p->info.poll_ms;     /* fresh value: the next read can wait */
        if (verbose)
            fprintf(stderr, "knxcd: %s = %g (%s from %u.%u.%u)\n", p->info.path, v,
                    apci == APCI_WRITE ? "write" : "response", src >> 12, (src >> 8) & 15, src & 0xff);
    }
}

/* the write cache: a GroupValueWrite when the commanded value changes */
static void command_point(struct kpoint *p)
{
    struct bms_command c;
    if (devctl(p->fd, DCMD_BMS_COMMAND, &c, sizeof c, NULL) != EOK || !c.active)
        return;                                 /* KNX has no relinquish: a released command leaves the device */
    if (p->have_written && c.seq == p->written_seq)
        return;
    uint8_t data[4], small = 0;
    int n = encode(p, c.value, data, &small);
    if (n < 0) {
        fprintf(stderr, "knxcd: %s: %g does not fit DPT %d.%03d\n", p->info.path, c.value, p->dpt_main, p->dpt_sub);
    } else if (send_group(p->write_ga, APCI_WRITE, small, data, n) == 0) {
        if (verbose)
            fprintf(stderr, "knxcd: wrote %s = %g (priority %d)\n", p->info.path, c.value, c.priority);
        p->next_read = now_ms() + 2000;         /* if the actuator does not report its status, ask for it */
    } else {
        return;                                 /* retry on the next round */
    }
    p->written_seq = c.seq;
    p->have_written = 1;
}

static int open_socket(const char *ifname, const char *mcast, int ttl)
{
    struct in_addr ifaddr = {0};
    struct ifaddrs *list, *a;
    int found = 0;
    if (getifaddrs(&list) == 0) {
        for (a = list; a; a = a->ifa_next)
            if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && !strcmp(a->ifa_name, ifname)) {
                ifaddr = ((struct sockaddr_in *)a->ifa_addr)->sin_addr;
                found = 1;
            }
        freeifaddrs(list);
    }
    if (!found)
        return -1;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == -1)
        return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(KNX_PORT), .sin_addr.s_addr = INADDR_ANY};
    struct ip_mreq mr;
    memset(&mr, 0, sizeof mr);
    inet_pton(AF_INET, mcast, &mr.imr_multiaddr);
    mr.imr_interface = ifaddr;
    unsigned char loop = 0, t = (unsigned char)ttl;
    if (bind(s, (struct sockaddr *)&local, sizeof local) == -1 ||
        setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) == -1 ||
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof ifaddr) == -1 ||
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) == -1 ||
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &t, sizeof t) == -1) {
        fprintf(stderr, "knxcd: multicast %s on %s: %s\n", mcast, ifname, strerror(errno));
        close(s);
        return -2;
    }
    group_addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(KNX_PORT), .sin_addr = mr.imr_multiaddr};
    return s;
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char **argv)
{
    const char *pconf = NULL, *kconf = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:k:n:v")) != -1) {
        switch (opt) {
        case 'c': pconf = optarg; break;
        case 'k': kconf = optarg; break;
        case 'n': conn = optarg; break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (!pconf || !kconf || !conn)
        goto usage;
    char kv[512], iface[32] = "", ia[24] = "15.15.250", mcast[24] = "224.0.23.12", buf[16];
    if (load_connection(kconf, kv, sizeof kv) || load_points(pconf) <= 0)
        return 1;
    kv_get(kv, "iface", iface, sizeof iface);
    kv_get(kv, "individual-address", ia, sizeof ia);
    kv_get(kv, "multicast", mcast, sizeof mcast);
    int ttl = kv_get(kv, "ttl", buf, sizeof buf) ? atoi(buf) : 16;
    struct in_addr check;
    if (!iface[0] || parse_ia(ia, &own_ia) || inet_pton(AF_INET, mcast, &check) != 1) {
        fprintf(stderr, "knxcd: %s needs iface, a valid individual-address (area.line.device) and multicast\n", conn);
        return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    /* at boot the interface may not have an address yet: wait instead of crash-looping under SLM */
    for (int waited = 0; !stop; waited++) {
        sock = open_socket(iface, mcast, ttl);
        if (sock >= 0)
            break;
        if (sock == -2)
            return 1;
        if (waited % 10 == 0)
            fprintf(stderr, "knxcd: waiting for an IPv4 address on %s\n", iface);
        sleep(1);
    }
    fprintf(stderr, "knxcd: %s: routing on %s:%d via %s as %s, %d points\n", conn, mcast, KNX_PORT, iface, ia, npts);

    uint64_t start = now_ms(), last_stats = start;
    for (int i = 0; i < npts; i++)
        pts[i].next_read = start + (uint64_t)(i * 100);     /* read every status once at start, spread out */
    while (!stop) {
        for (int i = 0; i < npts; i++)
            if (pts[i].info.writable)
                command_point(&pts[i]);
        uint64_t now = now_ms();
        for (int i = 0; i < npts; i++)
            if (pts[i].next_read <= now) {
                /* until the first answer, ask every 10 s: a telegram sent while joining the group can be lost */
                pts[i].next_read = now + (pts[i].have_value || pts[i].info.poll_ms < 10000 ? (uint64_t)pts[i].info.poll_ms : 10000u);
                send_group(pts[i].status_ga, APCI_READ, 0, NULL, 0);
            }
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(sock, &rd);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};    /* commands are checked every 100 ms */
        if (select(sock + 1, &rd, NULL, NULL, &tv) > 0) {
            uint8_t f[600];
            ssize_t n = recv(sock, f, sizeof f, 0);
            if (n > 0)
                handle(f, n);
        }
        if (verbose && now - last_stats >= 60000) {
            last_stats = now;
            fprintf(stderr, "knxcd: %s telegrams in %llu out %llu malformed %llu\n", conn, (unsigned long long)stats.rx,
                    (unsigned long long)stats.tx, (unsigned long long)stats.bad);
        }
    }
    close(sock);
    return 0;

usage:
    fprintf(stderr, "usage: knxcd -c points.conf -k connections.conf -n <connection> [-v]\n");
    return 2;
}
