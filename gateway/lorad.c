/*
 * lorad - raw LoRa (point-to-point, not LoRaWAN) receiver for one radio connection; feeds bmsd over devctl.
 *
 * The radio is an iFrogLab LoRa USB dongle (Semtech SX1272 behind a microcontroller, USB CDC, 115200 8N1) on QNX's
 * devc-serusb. lorad sets the radio up from connections.conf, asks it for received data a few times a second and
 * hands each reading to bmsd with the time the node measured it.
 *
 * Frame (16 bytes, the most the dongle carries), big-endian:
 *   0     version (1)
 *   1     node id (the equipment's device number in the point file)
 *   2-5   counter: the node's UTC time of the reading, in seconds since 1970
 *   6-11  three 16-bit readings (fields 0, 1, 2), scaled by the point's scale
 *   12-15 the first 4 bytes of HMAC-SHA256(key, bytes 0-11), key shared by node and gateway
 * A frame is dropped if its tag is wrong (forged or damaged), if its counter is not newer than the node's last one
 * (replayed), or if it is more than 5 minutes old or BMS_MAX_FUTURE_S ahead (bmsd checks the future limit too).
 * A 4-byte tag stops casual spoofing, not a determined attacker who can try many frames; readings are not secret.
 * Dropped frames are logged to slog2 (buffer "lorad").
 *
 * points.conf: protocol lora, connection = -n, device = node id, locator = field 0..2, encoding int16/uint16, scale.
 * connections.conf: device=/dev/serusb1 frequency-mhz=920.0 bandwidth-khz=125 spreading-factor=9 coding-rate=5
 *                   power-dbm=2 key-file=<64 hex digits, not readable by others>
 * Points go stale (bmsd) after 3 x poll-ms without a reading. If the dongle stops answering, the points are marked
 * comm-failure and lorad opens and sets up the radio again every 5 s.
 *
 * usage: lorad -c points.conf -k connections.conf -n <connection> [-v]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/slog2.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include "bms.h"

#define MAX_POINTS 32
#define MAX_NODES 16
#define FRAME_LEN 16
#define FIELDS 3
#define TAG_LEN 4
#define MAX_AGE_S 300
#define POLL_MS 250
#define REOPEN_MS 5000u
#define REPLY_MS 500

/* dongle protocol (iFrogLab IL-LORA1272 UART data spec): header, command, length, data, XOR of all bytes */
#define HDR 0xC1            /* SX1272 */
#define CMD_RESET 0x01
#define CMD_MODE 0x03       /* mode, frequency (3 bytes, units of 10 kHz: the firmware reports 915 MHz as 91500, not
                                the 61.035 Hz register steps the data sheet describes), power */
#define CMD_LORA 0x04       /* bandwidth, coding rate, spreading factor */
#define CMD_RECV 0x06
#define REP_ACK 0xAA
#define REP_ERROR 0xFF
#define MODE_RX 0x03

struct lpoint {
    char path[64];
    int node, field, is_signed, fd;
    double scale;
};

struct node {
    int id;
    uint32_t last;          /* counter of the last accepted frame */
};

static struct lpoint pts[MAX_POINTS];
static int npts;
static struct node nodes[MAX_NODES];
static int nnodes;
static unsigned char key[32];
static int verbose;
static volatile sig_atomic_t stop;
static unsigned long n_ok, n_tag, n_replay, n_age, n_unknown, n_bad;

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
    fprintf(stderr, "lorad: %s\n", line);
}

static void log_open(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers = 1;
    cfg.buffer_set_name = "lorad";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "lorad";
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

static struct node *node_get(int id, int add)
{
    for (int i = 0; i < nnodes; i++)
        if (nodes[i].id == id)
            return &nodes[i];
    if (!add || nnodes == MAX_NODES)
        return NULL;
    nodes[nnodes].id = id;
    nodes[nnodes].last = 0;
    return &nodes[nnodes++];
}

static int load_points(const char *file, const char *conn)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "lorad: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *col[13];
        if (split_tabs(line, col, 13) != 13 || strcmp(col[2], "lora") || strcmp(col[3], conn))
            continue;
        struct lpoint *p = &pts[npts];
        snprintf(p->path, sizeof p->path, "%s", col[0]);
        p->node = atoi(col[4]);
        p->field = atoi(col[5]);
        p->is_signed = strcmp(col[6], "uint16") != 0;
        p->scale = strtod(col[7], NULL);
        if (p->field < 0 || p->field >= FIELDS || p->node < 1 || p->node > 255 || !node_get(p->node, 1)) {
            fprintf(stderr, "lorad: %s: bad node %d or field %d (or too many nodes)\n", p->path, p->node, p->field);
            fclose(f);
            return -1;
        }
        char path[160];
        snprintf(path, sizeof path, "%s/%s", BMS_PREFIX, p->path);
        if ((p->fd = open(path, O_RDONLY)) == -1) {
            fprintf(stderr, "lorad: %s: %s (is bmsd running?)\n", path, strerror(errno));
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
        fprintf(stderr, "lorad: %s: %s\n", file, strerror(errno));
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
        fprintf(stderr, "lorad: connection %s not in %s\n", conn, file);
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

static int load_key(const char *file)
{
    int fd = open(file, O_RDONLY);
    struct stat st;
    if (fd == -1 || fstat(fd, &st) == -1) {
        fprintf(stderr, "lorad: key %s: %s\n", file, strerror(errno));
        if (fd != -1)
            close(fd);
        return -1;
    }
    if (st.st_mode & 077) {
        fprintf(stderr, "lorad: key %s must not be readable by group or others (chmod 600)\n", file);
        close(fd);
        return -1;
    }
    char hex[80];
    ssize_t n = read(fd, hex, sizeof hex - 1);
    close(fd);
    if (n < 64) {
        fprintf(stderr, "lorad: key %s: need 64 hex digits\n", file);
        return -1;
    }
    for (int i = 0; i < 32; i++) {
        unsigned b;
        if (sscanf(hex + 2 * i, "%2x", &b) != 1) {
            fprintf(stderr, "lorad: key %s: need 64 hex digits\n", file);
            return -1;
        }
        key[i] = (unsigned char)b;
    }
    OPENSSL_cleanse(hex, sizeof hex);
    return 0;
}

static void push_all_comm(void)
{
    for (int i = 0; i < npts; i++) {
        struct bms_update u = {.value = 0, .quality = BMS_Q_COMM};
        devctl(pts[i].fd, DCMD_BMS_UPDATE, &u, sizeof u, NULL);
    }
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void hexdump(const char *what, const unsigned char *b, int n)
{
    char s[3 * 40 + 1];
    int k = 0;
    for (int i = 0; i < n && i < 40; i++)
        k += snprintf(s + k, sizeof s - (size_t)k, "%02x ", b[i]);
    s[k] = '\0';
    fprintf(stderr, "lorad: %s %s\n", what, s);
}

static int read_full(int fd, unsigned char *b, int n, int64_t deadline)
{
    int got = 0;
    while (got < n) {
        int wait = (int)(deadline - now_ms());
        if (wait <= 0)
            return got;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int r = poll(&pfd, 1, wait);
        if (r < 0 && errno != EINTR)
            return -1;
        if (r <= 0)
            continue;
        ssize_t k = read(fd, b + got, (size_t)(n - got));
        if (k < 0 && errno != EINTR && errno != EAGAIN)
            return -1;
        if (k > 0)
            got += (int)k;
    }
    return got;
}

/*
 * Send one command and read its reply: header, reply code, length, data, XOR. Returns the reply code with the
 * data in out (*outlen bytes), 0 if there was no complete reply in time, -1 if the line failed.
 */
static int transact(int fd, int cmd, const unsigned char *data, int len, unsigned char *out, int *outlen)
{
    unsigned char req[24];
    int n = 0;
    req[n++] = HDR;
    req[n++] = (unsigned char)cmd;
    req[n++] = (unsigned char)len;
    memcpy(req + n, data, (size_t)len);
    n += len;
    unsigned char x = 0;
    for (int i = 0; i < n; i++)
        x ^= req[i];
    req[n++] = x;
    tcflush(fd, TCIFLUSH);
    if (verbose > 1)
        hexdump(">", req, n);
    if (write(fd, req, (size_t)n) != n)
        return -1;
    int64_t deadline = now_ms() + REPLY_MS;
    unsigned char h[3];
    /* skip anything before the header byte */
    for (;;) {
        int r = read_full(fd, h, 1, deadline);
        if (r <= 0)
            return r;
        if (h[0] == HDR)
            break;
    }
    int r = read_full(fd, h + 1, 2, deadline);
    if (r < 2)
        return r < 0 ? -1 : 0;
    int dlen = h[2];
    unsigned char body[260];
    r = read_full(fd, body, dlen + 1, deadline);
    if (r < dlen + 1)
        return r < 0 ? -1 : 0;
    if (verbose > 1) {
        unsigned char all[264];
        memcpy(all, h, 3);
        memcpy(all + 3, body, (size_t)dlen + 1);
        hexdump("<", all, dlen + 4);
    }
    x = h[0] ^ h[1] ^ h[2];
    for (int i = 0; i < dlen; i++)
        x ^= body[i];
    if (x != body[dlen]) {
        n_bad++;
        return 0;
    }
    if (out && outlen) {
        memcpy(out, body, (size_t)dlen);
        *outlen = dlen;
    }
    return h[1];
}

struct radio {
    char dev[64];
    double mhz;
    int bw, cr, sf, power;
};

static int radio_open(const struct radio *rc)
{
    int fd = open(rc->dev, O_RDWR | O_NOCTTY);
    if (fd == -1)
        return -1;
    struct termios t;
    if (tcgetattr(fd, &t) == 0) {
        cfmakeraw(&t);
        cfsetispeed(&t, B115200);
        cfsetospeed(&t, B115200);
        t.c_cflag &= ~(CSTOPB | PARENB | IHFLOW | OHFLOW);
        t.c_cflag |= CS8 | CLOCAL | CREAD;
        tcsetattr(fd, TCSANOW, &t);
    }
    unsigned char lora[3] = {
        (unsigned char)(rc->bw == 500 ? 3 : rc->bw == 250 ? 2 : 1),
        (unsigned char)(rc->cr - 4),
        (unsigned char)(rc->sf - 5),
    };
    uint32_t f = (uint32_t)(rc->mhz * 100 + 0.5);
    unsigned char mode[5] = {MODE_RX, (unsigned char)(f >> 16), (unsigned char)(f >> 8), (unsigned char)f,
                             (unsigned char)(rc->power - 2)};
    if (transact(fd, CMD_RESET, NULL, 0, NULL, NULL) != REP_ACK ||
        transact(fd, CMD_LORA, lora, 3, NULL, NULL) != REP_ACK ||
        transact(fd, CMD_MODE, mode, 5, NULL, NULL) != REP_ACK) {
        close(fd);
        errno = EIO;
        return -1;
    }
    return fd;
}

/*
 * The dongle's receive reply is the last frame received followed by two more bytes (seen: ff cb, probably the signal
 * strength, -53, but the data sheet does not say), sometimes with 16 zero bytes in between. It keeps returning the
 * same frame until a new one arrives; the counter check below ignores the repeats.
 */
static void handle_frame(const unsigned char *b, int len)
{
    if (len < FRAME_LEN || b[0] != 1) {
        n_bad++;
        if (verbose)
            hexdump("not a gateway frame:", b, len);
        return;
    }
    struct node *nd = node_get(b[1], 0);
    if (!nd) {
        n_unknown++;
        return;
    }
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int maclen = 0;
    if (!HMAC(EVP_sha256(), key, sizeof key, b, FRAME_LEN - TAG_LEN, mac, &maclen) ||
        CRYPTO_memcmp(mac, b + FRAME_LEN - TAG_LEN, TAG_LEN) != 0) {
        if (n_tag++ % 100 == 0)
            logf_(SLOG2_WARNING, "node %d: frame with a wrong tag dropped (forged or damaged; %lu so far)", b[1],
                  n_tag);
        return;
    }
    uint32_t ctr = (uint32_t)b[2] << 24 | (uint32_t)b[3] << 16 | (uint32_t)b[4] << 8 | b[5];
    if (ctr <= nd->last) {
        if (ctr < nd->last && n_replay++ % 100 == 0)       /* the same frame read twice is not a replay */
            logf_(SLOG2_WARNING, "node %d: replayed frame dropped (counter %u, last %u)", b[1], ctr, nd->last);
        return;
    }
    time_t now = time(NULL);
    if ((int64_t)ctr < (int64_t)now - MAX_AGE_S || (int64_t)ctr > (int64_t)now + BMS_MAX_FUTURE_S) {
        if (n_age++ % 100 == 0)
            logf_(SLOG2_WARNING, "node %d: frame time %u is %+lld s from the gateway clock, dropped", b[1], ctr,
                  (long long)ctr - (long long)now);
        return;
    }
    nd->last = ctr;
    n_ok++;
    for (int i = 0; i < npts; i++) {
        struct lpoint *p = &pts[i];
        if (p->node != b[1])
            continue;
        uint16_t raw = (uint16_t)(b[6 + 2 * p->field] << 8 | b[7 + 2 * p->field]);
        double v = (p->is_signed ? (double)(int16_t)raw : (double)raw) * p->scale;
        struct bms_update_at u = {.value = v, .quality = BMS_Q_OK, .ts_sec = ctr, .ts_nsec = 0};
        int rc = devctl(p->fd, DCMD_BMS_UPDATE_AT, &u, sizeof u, NULL);
        if (rc != EOK)
            fprintf(stderr, "lorad: update %s: %s\n", p->path, strerror(rc));
        else if (verbose)
            fprintf(stderr, "lorad: %s = %g\n", p->path, v);
    }
}

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

int main(int argc, char **argv)
{
    const char *points = NULL, *conns = NULL, *conn = NULL, *query = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "c:k:n:q:v")) != -1) {
        switch (opt) {
        case 'c': points = optarg; break;
        case 'k': conns = optarg; break;
        case 'n': conn = optarg; break;
        case 'q': query = optarg; break;
        case 'v': verbose++; break;
        default: goto usage;
        }
    }
    if (query) {
        /* diagnostics: -q <device>,<command hex>[,<data hex>] sends one command and prints the reply */
        char dev[64], cmdhex[8] = "", datahex[64] = "";
        if (sscanf(query, "%63[^,],%7[^,],%63s", dev, cmdhex, datahex) < 2)
            goto usage;
        int fd = open(dev, O_RDWR | O_NOCTTY);
        if (fd == -1) {
            fprintf(stderr, "lorad: %s: %s\n", dev, strerror(errno));
            return 1;
        }
        struct termios t;
        if (tcgetattr(fd, &t) == 0) {
            cfmakeraw(&t);
            cfsetispeed(&t, B115200);
            cfsetospeed(&t, B115200);
            tcsetattr(fd, TCSANOW, &t);
        }
        unsigned char data[32], out[256];
        int n = 0, outlen = 0;
        for (const char *s = datahex; s[0] && s[1] && n < (int)sizeof data; s += 2) {
            unsigned b;
            sscanf(s, "%2x", &b);
            data[n++] = (unsigned char)b;
        }
        verbose = 2;
        int r = transact(fd, (int)strtol(cmdhex, NULL, 16), data, n, out, &outlen);
        close(fd);
        printf("reply 0x%02x, %d data bytes\n", r < 0 ? 0 : r, outlen);
        return r > 0 ? 0 : 1;
    }
    if (!points || !conns || !conn)
        goto usage;

    char kv[512], buf[160];
    struct radio rc = {.mhz = 920.0, .bw = 125, .cr = 5, .sf = 9, .power = 2};
    if (load_connection(conns, conn, kv, sizeof kv) || load_points(points, conn) < 0)
        return 1;
    if (!npts) {
        fprintf(stderr, "lorad: no lora points for connection %s\n", conn);
        return 1;
    }
    if (!kv_get(kv, "device", rc.dev, sizeof rc.dev) || !kv_get(kv, "key-file", buf, sizeof buf)) {
        fprintf(stderr, "lorad: connection %s needs device= and key-file=\n", conn);
        return 1;
    }
    if (load_key(buf))
        return 1;
    if (kv_get(kv, "frequency-mhz", buf, sizeof buf))
        rc.mhz = strtod(buf, NULL);
    if (kv_get(kv, "bandwidth-khz", buf, sizeof buf))
        rc.bw = atoi(buf);
    if (kv_get(kv, "spreading-factor", buf, sizeof buf))
        rc.sf = atoi(buf);
    if (kv_get(kv, "coding-rate", buf, sizeof buf))
        rc.cr = atoi(buf);
    if (kv_get(kv, "power-dbm", buf, sizeof buf))
        rc.power = atoi(buf);
    /* the radio's own limits, and Australia's 915-928 MHz band for the whole channel */
    double half = rc.bw / 2000.0;
    if (rc.mhz - half < 915.0 || rc.mhz + half > 928.0 || (rc.bw != 125 && rc.bw != 250 && rc.bw != 500) ||
        rc.sf < 6 || rc.sf > 12 || rc.cr < 5 || rc.cr > 8 || rc.power < 2 || rc.power > 17) {
        fprintf(stderr, "lorad: connection %s: radio settings outside 915-928 MHz or the radio's limits\n", conn);
        return 1;
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    log_open();
    logf_(SLOG2_INFO, "%d points from %d node(s) on %s, %.3f MHz %d kHz SF%d 4/%d", npts, nnodes, rc.dev, rc.mhz,
          rc.bw, rc.sf, rc.cr);

    int fd = -1, failed = 0, misses = 0;
    int64_t last_stats = now_ms();
    while (!stop) {
        if (fd == -1) {
            if ((fd = radio_open(&rc)) == -1) {
                if (!failed) {
                    logf_(SLOG2_ERROR, "%s: %s; retrying every %u s", rc.dev, strerror(errno), REOPEN_MS / 1000);
                    push_all_comm();
                    failed = 1;
                }
                for (unsigned w = 0; w < REOPEN_MS && !stop; w += 250)
                    usleep(250000);
                continue;
            }
            logf_(SLOG2_INFO, "%s: radio set up, receiving", rc.dev);
            failed = 0;
        }
        unsigned char data[256];          /* the reply length byte can say up to 255 */
        int dlen = 0;
        int r = transact(fd, CMD_RECV, NULL, 0, data, &dlen);
        if (r > 0)
            misses = 0;
        if (r == 0x86 && dlen > 0)
            handle_frame(data, dlen);
        else if (r > 0 && r != 0x86 && verbose)
            fprintf(stderr, "lorad: reply 0x%02x to receive\n", r);
        if (r < 0 || (r == 0 && ++misses >= 4)) {
            /* the line failed or the dongle stopped answering (unplugged, hung): set it up again */
            logf_(SLOG2_WARNING, "%s: no answer from the radio; setting it up again", rc.dev);
            close(fd);
            fd = -1;
            misses = 0;
            continue;
        }
        if (now_ms() - last_stats >= 600000) {
            last_stats = now_ms();
            logf_(SLOG2_INFO, "frames: %lu ok, %lu wrong tag, %lu replayed, %lu out of time, %lu unknown node, %lu bad",
                  n_ok, n_tag, n_replay, n_age, n_unknown, n_bad);
        }
        usleep(POLL_MS * 1000);
    }
    if (fd != -1)
        close(fd);
    OPENSSL_cleanse(key, sizeof key);
    return 0;

usage:
    fprintf(stderr, "usage: lorad -c points.conf -k connections.conf -n <connection> [-v]\n"
                    "       lorad -q <device>,<command hex>[,<data hex>]   (send one command to the radio)\n");
    return 2;
}
