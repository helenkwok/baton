/*
 * obixd - the gateway's oBIX 1.1 server: every /dev/bms point as an oBIX point over HTTPS, for supervisors and
 * tools that speak oBIX (Niagara-era systems, VOLTTRON's oBIX driver, ...). The protocol is in ../obix (a
 * portable library with its own host tests); this file adds TLS, the connections and /dev/bms.
 *
 * Points: the same list as the BACnet and OPC UA servers (bacnet-objects.conf). Commandable points
 * (analog-value, binary-value marked commandable) are obix:WritablePoint: a write (PUT, writePoint, Niagara-style
 * "set") goes to /dev/bms as "<value>@<priority>" (-w, default 10, the level of the MQTT commands, so an operator
 * at 8 still wins), "auto" or a null value relinquishes that priority. bmsd's permission, range and priority rules
 * decide, as for every other protocol. Status: stale or no communication -> down, out of range or invalid ->
 * fault, a command at priority 1..8 in effect -> overridden.
 *
 * Security: HTTPS only (TLS 1.2 or later), and every request needs a login (HTTP Basic). Accounts are files made
 * on the gateway by gateway/obix-users.sh: <secret>/obix-rw-<user>.pw (read and write) and obix-ro-<user>.pw
 * (read only); obixd keeps only a SHA-256 of each password and compares in constant time. A refused login is
 * logged, answered after 1 s and the connection closed. At most -m connections at once (default 16), each with
 * 10 s socket timeouts and 30 s to send one request. The server certificate (ECDSA P-256, self-signed, 10 years,
 * for the host name and the gateway's IPv4 addresses) is made on first start in <cert-dir>/cert.pem and key.pem;
 * clients that verify certificates need cert.pem in their trust store, or replace the pair with a CA-signed one.
 * Log: slog2 buffer "obixd" (start, refused logins, every write with its user).
 *
 * usage: obixd -b bacnet-objects.conf -k connections.conf [-p port] [-w priority] [-C cert-dir] [-U secret-dir]
 *              [-m max-connections] [-v]
 *   port 8443 by default (unprivileged, as the gateway user)
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/slog2.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <ifaddrs.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "bms.h"
#include "../obix/obix.h"

#define MAX_POINTS 256
#define MAX_USERS 16
#define READ_TIMEOUT_MS 200
#define WRITE_TIMEOUT_MS 1000
#define SOCK_TIMEOUT_S 10
#define REQUEST_DEADLINE_S 30
#define MAX_REQUESTS_PER_CONN 100
#define GW_HOME "/data/home/qnxuser/gw"

struct point {
    char path[96];
    int fd, wfd;
};

struct user {
    char name[64];
    unsigned char sha[32];
    enum obix_role role;
};

static struct point pts[MAX_POINTS];
static struct obix_point opts[MAX_POINTS];
static int npts;
static struct user users[MAX_USERS];
static int nusers;
static unsigned write_prio = 10;
static int verbose;
static struct obix_server *srv;
static SSL_CTX *tls;
static unsigned max_conns = 16;
static unsigned nconns;
static pthread_mutex_t conns_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---------- log (slog2 buffer "obixd") ---------- */

static slog2_buffer_t logbuf;
static int have_slog;

static void logf_(int severity, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (have_slog)
        slog2c(logbuf, 0, (uint8_t)severity, line);
    fprintf(stderr, "obixd: %s\n", line);
}

static void log_open(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers = 1;
    cfg.buffer_set_name = "obixd";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "obixd";
    cfg.buffer_config[0].num_pages = 4;
    have_slog = slog2_register(&cfg, &logbuf, 0) == 0;
}

static void bms_deadline(unsigned ms)
{
    uint64_t ns = (uint64_t)ms * 1000000u;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
}

/* ---------- configuration ---------- */

static int load_points(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "obixd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *col[6], *save, *tok = strtok_r(line, "\t\n", &save);
        int n = 0;
        while (tok && n < 6) {
            col[n++] = tok;
            tok = strtok_r(NULL, "\t\n", &save);
        }
        if (n < 5)
            continue;
        int is_bool = !strcmp(col[0], "binary-input") || !strcmp(col[0], "binary-value");
        int value_obj = !strcmp(col[0], "analog-value") || !strcmp(col[0], "binary-value");
        if (!is_bool && strcmp(col[0], "analog-input") && strcmp(col[0], "analog-value")) {
            fprintf(stderr, "obixd: %s: object type %s not served\n", col[2], col[0]);
            continue;
        }
        struct point *p = &pts[npts];
        struct obix_point *o = &opts[npts];
        memset(p, 0, sizeof *p);
        memset(o, 0, sizeof *o);
        snprintf(p->path, sizeof p->path, "%s", col[2]);
        snprintf(o->path, sizeof o->path, "%s", col[2]);
        snprintf(o->units, sizeof o->units, "%s", col[3]);
        snprintf(o->display_name, sizeof o->display_name, "%s", n > 5 ? col[5] : "");
        o->is_bool = is_bool;
        o->writable = value_obj && !strcmp(col[4], "yes");
        o->min = o->max = NAN;
        p->wfd = -1;
        char dev[160];
        snprintf(dev, sizeof dev, "%s/%s", BMS_PREFIX, p->path);
        if ((p->fd = open(dev, O_RDONLY)) == -1 || (o->writable && (p->wfd = open(dev, O_WRONLY)) == -1)) {
            fprintf(stderr, "obixd: %s: %s (is bmsd running?)\n", dev, strerror(errno));
            fclose(f);
            return -1;
        }
        struct bms_info info;
        bms_deadline(READ_TIMEOUT_MS);
        if (devctl(p->fd, DCMD_BMS_INFO, &info, sizeof info, NULL) == EOK && !is_bool) {
            o->min = info.min;
            o->max = info.max;
        }
        npts++;
    }
    fclose(f);
    return npts;
}

static void load_server_name(const char *file, char *name, size_t nl)
{
    FILE *f = fopen(file, "r");
    if (!f)
        return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (line[0] == '#' || !tab)
            continue;
        *tab = '\0';
        if (strcmp(line, "bacnet-server"))
            continue;
        char *save, *kv = strtok_r(tab + 1, " \n", &save);
        for (; kv; kv = strtok_r(NULL, " \n", &save))
            if (!strncmp(kv, "name=", 5))
                snprintf(name, nl, "%s", kv + 5);
    }
    fclose(f);
}

/* <secret>/obix-rw-<user>.pw and obix-ro-<user>.pw (gateway/obix-users.sh) */
static void load_users(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while (nusers < MAX_USERS && (e = readdir(d))) {
        const char *nm = e->d_name;
        size_t l = strlen(nm);
        enum obix_role role = !strncmp(nm, "obix-rw-", 8) ? OBIX_ROLE_WRITE
                            : !strncmp(nm, "obix-ro-", 8) ? OBIX_ROLE_READ : OBIX_ROLE_NONE;
        if (role == OBIX_ROLE_NONE || l <= 11 || strcmp(nm + l - 3, ".pw") || l - 11 >= sizeof users[0].name)
            continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, nm);
        FILE *f = fopen(path, "r");
        struct stat st;
        char pw[256];
        if (!f)
            continue;
        if (fstat(fileno(f), &st) || (st.st_mode & 077) || !fgets(pw, sizeof pw, f)) {
            fprintf(stderr, "obixd: %s: unreadable or not mode 600; skipped\n", path);
            fclose(f);
            continue;
        }
        fclose(f);
        pw[strcspn(pw, "\r\n")] = '\0';
        if (strlen(pw) < 12) {
            fprintf(stderr, "obixd: %s: password shorter than 12 characters; skipped\n", path);
            continue;
        }
        struct user *u = &users[nusers++];
        snprintf(u->name, sizeof u->name, "%.*s", (int)(l - 11), nm + 8);
        EVP_Digest(pw, strlen(pw), u->sha, NULL, EVP_sha256(), NULL);
        OPENSSL_cleanse(pw, sizeof pw);
        u->role = role;
    }
    closedir(d);
}

/* ---------- callbacks for the obix library ---------- */

static enum obix_status status_of(const struct bms_value *v)
{
    switch (v->quality) {
    case BMS_Q_OK: return v->cmd_priority >= 1 && v->cmd_priority <= 8 ? OBIX_ST_OVERRIDDEN : OBIX_ST_OK;
    case BMS_Q_RANGE:
    case BMS_Q_INVALID: return OBIX_ST_FAULT;
    default: return OBIX_ST_DOWN; /* no value yet, stale, no communication */
    }
}

static int cb_read(void *ctx, int idx, struct obix_value *o)
{
    (void)ctx;
    struct point *p = &pts[idx];
    struct bms_value v;
    bms_deadline(READ_TIMEOUT_MS);
    if (devctl(p->fd, DCMD_BMS_READ, &v, sizeof v, NULL) != EOK)
        return -1;
    memset(o, 0, sizeof *o);
    o->has_value = v.quality != BMS_Q_UNINIT;
    o->value = v.value;
    o->status = status_of(&v);
    o->ts_sec = v.ts_sec;
    o->ts_nsec = v.ts_nsec;
    o->seq = v.update_seq;
    if (opts[idx].writable) {
        struct bms_priority_array pa;
        bms_deadline(READ_TIMEOUT_MS);
        if (devctl(p->fd, DCMD_BMS_PA, &pa, sizeof pa, NULL) == EOK) {
            o->has_pa = 1;
            o->pa_set = pa.set;
            memcpy(o->pa, pa.value, sizeof o->pa);
            o->seq = v.update_seq * 2654435761u + pa.cmd_seq;
        }
    }
    return 0;
}

static enum obix_werr cb_write(void *ctx, int idx, const char *user, const char *text, char *why, size_t n)
{
    (void)ctx;
    struct point *p = &pts[idx];
    char cmd[128];
    snprintf(cmd, sizeof cmd, "%s@%u#obix %.32s", text, write_prio, user ? user : "?");
    errno = 0;
    bms_deadline(WRITE_TIMEOUT_MS);
    int err = write(p->wfd, cmd, strlen(cmd)) == (ssize_t)strlen(cmd) ? 0 : errno ? errno : EIO;
    if (err) {
        logf_(SLOG2_WARNING, "user %s: write %s %s refused: %s", user, p->path, cmd, strerror(err));
        snprintf(why, n, "%s", err == ERANGE ? "value out of range" : err == ETIMEDOUT ? "bmsd did not answer"
                              : strerror(err));
        return err == ERANGE ? OBIX_W_RANGE : err == EACCES || err == EPERM ? OBIX_W_PERMISSION
             : err == EINVAL ? OBIX_W_TYPE : OBIX_W_FAILED;
    }
    logf_(SLOG2_INFO, "user %s: write %s %s", user, p->path, cmd);
    return OBIX_W_OK;
}

static enum obix_role cb_login(void *ctx, const char *user, const char *password)
{
    (void)ctx;
    unsigned char sha[32];
    EVP_Digest(password, strlen(password), sha, NULL, EVP_sha256(), NULL);
    enum obix_role role = OBIX_ROLE_NONE;
    for (int i = 0; i < nusers; i++) /* every account is compared, so the time does not tell which matched */
        if (CRYPTO_memcmp(users[i].sha, sha, sizeof sha) == 0 && !strcmp(users[i].name, user))
            role = users[i].role;
    OPENSSL_cleanse(sha, sizeof sha);
    return role;
}

/* ---------- TLS ---------- */

static int make_certificate(const char *cert, const char *key)
{
    char host[64] = "localhost", cn[96], san[512];
    gethostname(host, sizeof host);
    host[sizeof host - 1] = '\0';
    snprintf(cn, sizeof cn, "obixd@%s", host);
    /* the host name and every IPv4 address the gateway has now, so clients that check the name can connect by
       address; after an address change, delete cert.pem and key.pem and restart obixd for a new pair */
    int sl = snprintf(san, sizeof san, "DNS:%s", host);
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
            char ip[INET_ADDRSTRLEN];
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET ||
                !inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip) ||
                strstr(san, ip) || sl + 4 + (int)strlen(ip) >= (int)sizeof san)
                continue;
            sl += snprintf(san + sl, sizeof san - (size_t)sl, ",IP:%s", ip);
        }
        freeifaddrs(ifs);
    }
    EVP_PKEY *k = EVP_EC_gen("P-256");
    X509 *x = X509_new();
    int ok = 0;
    if (k && x) {
        uint64_t serial;
        RAND_bytes((unsigned char *)&serial, sizeof serial);
        ASN1_INTEGER_set_uint64(X509_get_serialNumber(x), serial >> 1);
        X509_set_version(x, 2);
        X509_gmtime_adj(X509_getm_notBefore(x), 0);
        X509_gmtime_adj(X509_getm_notAfter(x), 3650L * 86400);
        X509_set_pubkey(x, k);
        X509_NAME *nm = X509_get_subject_name(x);
        X509_NAME_add_entry_by_txt(nm, "O", MBSTRING_ASC, (const unsigned char *)"qnx-hackathon gateway", -1, -1, 0);
        X509_NAME_add_entry_by_txt(nm, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
        X509_set_issuer_name(x, nm);
        X509V3_CTX v3;
        X509V3_set_ctx_nodb(&v3);
        X509V3_set_ctx(&v3, x, x, NULL, NULL, 0);
        X509_EXTENSION *ex = X509V3_EXT_conf_nid(NULL, &v3, NID_subject_alt_name, san);
        if (ex) {
            X509_add_ext(x, ex, -1);
            X509_EXTENSION_free(ex);
        }
        if (X509_sign(x, k, EVP_sha256()) > 0) {
            int kfd = open(key, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            FILE *kf = kfd >= 0 ? fdopen(kfd, "w") : NULL;
            FILE *cf = fopen(cert, "w");
            ok = kf && cf && PEM_write_PrivateKey(kf, k, NULL, NULL, 0, NULL, NULL) && PEM_write_X509(cf, x);
            if (kf) fclose(kf); else if (kfd >= 0) close(kfd);
            if (cf) fclose(cf);
        }
    }
    X509_free(x);
    EVP_PKEY_free(k);
    if (ok)
        logf_(SLOG2_INFO, "new self-signed server certificate %s", cert);
    return ok ? 0 : -1;
}

static int tls_setup(const char *dir)
{
    char cert[256], key[256];
    mkdir(dir, 0755);
    snprintf(cert, sizeof cert, "%s/cert.pem", dir);
    snprintf(key, sizeof key, "%s/key.pem", dir);
    if (access(cert, R_OK) || access(key, R_OK)) {
        if (make_certificate(cert, key)) {
            fprintf(stderr, "obixd: cannot make a certificate in %s\n", dir);
            return -1;
        }
    }
    tls = SSL_CTX_new(TLS_server_method());
    if (!tls || !SSL_CTX_set_min_proto_version(tls, TLS1_2_VERSION) ||
        SSL_CTX_use_certificate_chain_file(tls, cert) != 1 ||
        SSL_CTX_use_PrivateKey_file(tls, key, SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(tls) != 1) {
        fprintf(stderr, "obixd: TLS setup with %s: ", cert);
        ERR_print_errors_fp(stderr);
        return -1;
    }
    SSL_CTX_set_options(tls, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION | SSL_OP_CIPHER_SERVER_PREFERENCE);
    return 0;
}

/* ---------- connections ---------- */

struct conn {
    int fd;
    char peer[64];
};

static int send_all(SSL *ssl, const char *p, size_t n)
{
    while (n) {
        int w = SSL_write(ssl, p, n > 1 << 20 ? 1 << 20 : (int)n);
        if (w <= 0)
            return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static time_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void *serve(void *arg)
{
    struct conn *c = arg;
    struct timeval tv = { SOCK_TIMEOUT_S, 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    size_t cap = OBIX_MAX_HEADER + OBIX_MAX_BODY + 16, len = 0;
    char *buf = malloc(cap);
    SSL *ssl = buf ? SSL_new(tls) : NULL;
    if (!ssl || !SSL_set_fd(ssl, c->fd) || SSL_accept(ssl) != 1)
        goto done;
    for (int nreq = 0; nreq < MAX_REQUESTS_PER_CONN; nreq++) {
        time_t deadline = mono() + REQUEST_DEADLINE_S;
        struct obix_request rq;
        int sent_continue = 0;
        long r;
        while ((r = obix_http_parse(buf, len, &rq)) == 0) {
            if (rq.header_len && rq.expect_continue && !sent_continue) {
                const char *cont = obix_http_continue();
                if (send_all(ssl, cont, strlen(cont)))
                    goto done;
                sent_continue = 1;
            }
            if (mono() > deadline || len == cap)
                goto done;
            int n = SSL_read(ssl, buf + len, (int)(cap - len));
            if (n <= 0)
                goto done;
            len += (size_t)n;
        }
        struct obix_buf out = { 0 };
        if (r < 0) {
            obix_http_error((int)-r, &out);
            send_all(ssl, out.p, out.len);
            obix_buf_free(&out);
            if (verbose)
                logf_(SLOG2_INFO, "%s: request refused (%ld)", c->peer, -r);
            goto done;
        }
        struct obix_result res;
        obix_server_handle(srv, &rq, "https", &out, &res);
        if (res.auth_failed) {
            /* answer a wrong login only after 1 s, then close: guessing costs a connection and a second each */
            logf_(SLOG2_WARNING, "login refused from %s", c->peer);
            sleep(1);
        }
        int sent = out.len && !out.failed ? send_all(ssl, out.p, out.len) : -1;
        obix_buf_free(&out);
        if (verbose)
            logf_(SLOG2_INFO, "%s %s %s %s", c->peer, res.user[0] ? res.user : "-", rq.method, rq.target);
        if (res.auth_failed)
            goto done;
        if (sent || !res.keep_alive)
            goto done;
        memmove(buf, buf + r, len - (size_t)r);
        len -= (size_t)r;
    }
done:
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    free(buf);
    close(c->fd);
    free(c);
    pthread_mutex_lock(&conns_lock);
    nconns--;
    pthread_mutex_unlock(&conns_lock);
    return NULL;
}

int main(int argc, char **argv)
{
    const char *bconf = NULL, *kconf = NULL, *certdir = GW_HOME "/etc/obix", *secret = GW_HOME "/etc/secret";
    unsigned port = 8443;
    int opt;
    while ((opt = getopt(argc, argv, "b:k:p:w:C:U:m:v")) != -1) {
        switch (opt) {
        case 'b': bconf = optarg; break;
        case 'k': kconf = optarg; break;
        case 'p': port = (unsigned)atoi(optarg); break;
        case 'w': write_prio = (unsigned)atoi(optarg); break;
        case 'C': certdir = optarg; break;
        case 'U': secret = optarg; break;
        case 'm': max_conns = (unsigned)atoi(optarg); break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (!bconf || !kconf || port == 0 || port > 65535 || write_prio < 1 || write_prio > 16 || write_prio == 6 ||
        max_conns < 1 || max_conns > 64)
        goto usage;
    signal(SIGPIPE, SIG_IGN);
    log_open();
    char name[64] = "QNX-building-gateway";
    load_server_name(kconf, name, sizeof name);
    if (load_points(bconf) <= 0)
        return 1;
    load_users(secret);
    if (nusers == 0)
        logf_(SLOG2_WARNING, "no accounts in %s (gateway/obix-users.sh); every login will be refused", secret);
    if (tls_setup(certdir))
        return 1;

    struct obix_callbacks cb = { .read = cb_read, .write = cb_write, .login = cb_login };
    struct obix_config cfg = {
        .server_name = name, .product_name = "obixd (qnx-hackathon gateway)", .product_version = "1.0",
        .product_url = "https://github.com/helenkwok/baton", .vendor_name = "qnx-hackathon", .tz = "UTC",
    };
    srv = obix_server_new(&cfg, opts, npts, &cb);
    if (!srv) {
        fprintf(stderr, "obixd: cannot start the oBIX server\n");
        return 1;
    }

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 16)) {
        fprintf(stderr, "obixd: port %u: %s\n", port, strerror(errno));
        return 1;
    }
    int nw = 0;
    for (int i = 0; i < npts; i++)
        nw += opts[i].writable;
    logf_(SLOG2_INFO, "\"%s\" on https port %u: %d points (%d writable, at priority %u), %d accounts, up to %u "
                      "connections", name, port, npts, nw, write_prio, nusers, max_conns);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int fd = accept(ls, (struct sockaddr *)&peer, &pl);
        if (fd < 0) {
            if (errno != EINTR)
                usleep(100000);
            continue;
        }
        pthread_mutex_lock(&conns_lock);
        int full = nconns >= max_conns;
        if (!full)
            nconns++;
        pthread_mutex_unlock(&conns_lock);
        struct conn *c = full ? NULL : malloc(sizeof *c);
        if (!c) {
            if (full && verbose)
                logf_(SLOG2_INFO, "connection limit (%u) reached; connection closed", max_conns);
            close(fd);
            if (!full) {
                pthread_mutex_lock(&conns_lock);
                nconns--;
                pthread_mutex_unlock(&conns_lock);
            }
            continue;
        }
        c->fd = fd;
        inet_ntop(AF_INET, &peer.sin_addr, c->peer, sizeof c->peer);
        pthread_t t;
        if (pthread_create(&t, &attr, serve, c)) {
            close(fd);
            free(c);
            pthread_mutex_lock(&conns_lock);
            nconns--;
            pthread_mutex_unlock(&conns_lock);
        }
    }

usage:
    fprintf(stderr, "usage: obixd -b bacnet-objects.conf -k connections.conf [-p port] [-w priority] [-C cert-dir] "
                    "[-U secret-dir] [-m max-connections] [-v]\n");
    return 2;
}
