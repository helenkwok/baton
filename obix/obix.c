/*
 * obix - a small oBIX 1.1 server library; see obix.h.
 * Contracts follow the oBIX 1.1 CS01 standard library (schemas/stdlib.obix) and XML schema (obix-v1.1.xsd).
 * SPDX-License-Identifier: Apache-2.0
 */
#define _POSIX_C_SOURCE 200809L
#include "obix.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <openssl/rand.h>

#define BUF_LIMIT (4u << 20)
#define MAX_SEGS 8
#define MAX_BATCH 64
#define HREF_MAX 256

/* ======================================================================================== buffers */

void obix_buf_free(struct obix_buf *b)
{
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

static void buf_put(struct obix_buf *b, const char *s, size_t n)
{
    if (b->failed)
        return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *p = cap <= BUF_LIMIT ? realloc(b->p, cap) : NULL;
        if (!p) {
            b->failed = 1;
            return;
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void buf_str(struct obix_buf *b, const char *s)
{
    buf_put(b, s, strlen(s));
}

static void buf_printf(struct obix_buf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) {
        b->failed = 1;
        return;
    }
    buf_put(b, tmp, (size_t)n);
}

/* name="value" with the value escaped for an XML attribute */
static void buf_attr(struct obix_buf *b, const char *name, const char *v)
{
    buf_printf(b, " %s=\"", name);
    for (const unsigned char *p = (const unsigned char *)v; *p; p++) {
        switch (*p) {
        case '&': buf_str(b, "&amp;"); break;
        case '<': buf_str(b, "&lt;"); break;
        case '>': buf_str(b, "&gt;"); break;
        case '"': buf_str(b, "&quot;"); break;
        case '\'': buf_str(b, "&apos;"); break;
        default:
            if (*p < 0x20)
                buf_printf(b, "&#x%x;", *p); /* tab, newline; other control characters cannot occur in XML 1.0 */
            else
                buf_put(b, (const char *)p, 1);
        }
    }
    buf_put(b, "\"", 1);
}

/* ======================================================================================== HTTP */

static int token_char(int c)
{
    return isalnum(c) || strchr("!#$%&'*+-.^_`|~", c);
}

static int target_ok(const char *t)
{
    if (t[0] != '/')
        return 0;
    for (const char *p = t; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("-._~/$", *p))
            return 0;
    /* no "." or ".." segments */
    for (const char *p = t; (p = strchr(p, '/')); p++) {
        if (p[1] == '.' && (p[2] == '/' || !p[2] || (p[2] == '.' && (p[3] == '/' || !p[3]))))
            return 0;
    }
    return 1;
}

static int host_ok(const char *h)
{
    for (const char *p = h; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("-.:[]", *p))
            return 0;
    return 1;
}

long obix_http_parse(const char *buf, size_t len, struct obix_request *rq)
{
    memset(rq, 0, sizeof *rq);
    /* the header block ends at the first empty line */
    size_t hend = 0;
    for (size_t i = 0; i + 3 < len && i + 4 <= OBIX_MAX_HEADER; i++)
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            hend = i + 4;
            break;
        }
    if (!hend) {
        if (len >= OBIX_MAX_HEADER)
            return -431;
        for (size_t i = 0; i < len; i++) /* refuse early what can never become a request */
            if (buf[i] == '\0' || (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')))
                return -400;
        return 0;
    }
    if (hend > OBIX_MAX_HEADER)
        return -431;

    /* request line */
    const char *p = buf, *end = buf + hend - 2;
    const char *eol = memchr(p, '\r', (size_t)(end - p));
    if (!eol || eol[1] != '\n')
        return -400;
    const char *sp1 = memchr(p, ' ', (size_t)(eol - p));
    if (!sp1 || sp1 == p || (size_t)(sp1 - p) >= sizeof rq->method)
        return -400;
    for (const char *q = p; q < sp1; q++)
        if (!isupper((unsigned char)*q))
            return -400;
    memcpy(rq->method, p, (size_t)(sp1 - p));
    const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2 || sp2 == sp1 + 1)
        return -400;
    if ((size_t)(sp2 - sp1 - 1) > OBIX_MAX_TARGET)
        return -414;
    memcpy(rq->target, sp1 + 1, (size_t)(sp2 - sp1 - 1));
    size_t vlen = (size_t)(eol - sp2 - 1);
    int http10;
    if (vlen == 8 && !memcmp(sp2 + 1, "HTTP/1.1", 8))
        http10 = 0;
    else if (vlen == 8 && !memcmp(sp2 + 1, "HTTP/1.0", 8))
        http10 = 1;
    else if (vlen == 8 && !memcmp(sp2 + 1, "HTTP/", 5))
        return -505;
    else
        return -400;
    rq->keep_alive = !http10;
    if (!target_ok(rq->target))
        return -400;

    /* header fields */
    int has_length = 0, nfields = 0;
    p = eol + 2;
    while (p < end) {
        eol = memchr(p, '\r', (size_t)(end - p) + 1);
        if (!eol || eol[1] != '\n')
            return -400;
        if (++nfields > 64)
            return -431;
        const char *colon = memchr(p, ':', (size_t)(eol - p));
        if (!colon || colon == p)
            return -400; /* also obsolete line folding (a line starting with a space) */
        for (const char *q = p; q < colon; q++)
            if (!token_char((unsigned char)*q))
                return -400;
        size_t nlen = (size_t)(colon - p);
        const char *v = colon + 1, *ve = eol;
        while (v < ve && (*v == ' ' || *v == '\t'))
            v++;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t'))
            ve--;
        for (const char *q = v; q < ve; q++)
            if ((unsigned char)*q < 0x20 && *q != '\t')
                return -400;
        size_t len_v = (size_t)(ve - v);
#define IS(n) (nlen == sizeof(n) - 1 && !strncasecmp(p, n, nlen))
        if (IS("Content-Length")) {
            if (has_length || len_v == 0 || len_v > 9)
                return -400;
            size_t n = 0;
            for (const char *q = v; q < ve; q++) {
                if (!isdigit((unsigned char)*q))
                    return -400;
                n = n * 10 + (size_t)(*q - '0');
            }
            if (n > OBIX_MAX_BODY)
                return -413;
            rq->content_length = n;
            has_length = 1;
        } else if (IS("Transfer-Encoding")) {
            return -501;
        } else if (IS("Host")) {
            if (rq->host[0] || len_v >= sizeof rq->host)
                return -400;
            memcpy(rq->host, v, len_v);
            if (!host_ok(rq->host))
                return -400;
        } else if (IS("Authorization")) {
            if (rq->auth[0] || len_v >= sizeof rq->auth)
                return -400;
            memcpy(rq->auth, v, len_v);
        } else if (IS("Connection")) {
            if (len_v == 5 && !strncasecmp(v, "close", 5))
                rq->keep_alive = 0;
            else if (len_v == 10 && !strncasecmp(v, "keep-alive", 10) && http10)
                rq->keep_alive = 1;
        } else if (IS("Expect")) {
            if (len_v == 12 && !strncasecmp(v, "100-continue", 12))
                rq->expect_continue = 1;
            else
                return -400; /* RFC 9110: 417 would also do; nothing else is defined */
        }
#undef IS
        p = eol + 2;
    }
    if (!http10 && !rq->host[0])
        return -400; /* RFC 9112 3.2: a 1.1 request without Host */
    int is_get = !strcmp(rq->method, "GET"), is_put = !strcmp(rq->method, "PUT"),
        is_post = !strcmp(rq->method, "POST");
    if (!is_get && !is_put && !is_post)
        return -405;
    if ((is_put || is_post) && !has_length)
        return -411;
    rq->header_len = hend;
    if (len - hend < rq->content_length)
        return 0;
    rq->body = buf + hend;
    return (long)(hend + rq->content_length);
}

static const char *reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 505: return "HTTP Version Not Supported";
    default: return "Error";
    }
}

static void http_reply(struct obix_buf *out, int status, const char *ctype, const char *extra, const char *body,
                       size_t blen, int keep)
{
    buf_printf(out, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                    "X-Content-Type-Options: nosniff\r\nConnection: %s\r\n%s\r\n",
               status, reason(status), ctype, blen, keep ? "keep-alive" : "close", extra ? extra : "");
    buf_put(out, body, blen);
}

void obix_http_error(int status, struct obix_buf *out)
{
    char body[64];
    int n = snprintf(body, sizeof body, "%d %s\n", status, reason(status));
    http_reply(out, status, "text/plain; charset=utf-8", status == 405 ? "Allow: GET, PUT, POST\r\n" : NULL, body,
               (size_t)n, 0);
}

const char *obix_http_continue(void)
{
    return "HTTP/1.1 100 Continue\r\n\r\n";
}

static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* "Basic <base64(user:password)>" -> user, password; 0 on success */
static int basic_auth(const char *h, char *user, size_t ul, char *pw, size_t pl)
{
    if (strncasecmp(h, "Basic ", 6))
        return -1;
    h += 6;
    while (*h == ' ')
        h++;
    unsigned char dec[384];
    size_t n = 0, len = strlen(h);
    if (len == 0 || len % 4 || len / 4 * 3 >= sizeof dec)
        return -1;
    for (size_t i = 0; i < len; i += 4) {
        int a = b64val(h[i]), b = b64val(h[i + 1]), c = h[i + 2] == '=' ? -2 : b64val(h[i + 2]),
            d = h[i + 3] == '=' ? -2 : b64val(h[i + 3]);
        if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2) || ((c == -2 || d == -2) && i + 4 != len))
            return -1;
        dec[n++] = (unsigned char)(a << 2 | b >> 4);
        if (c >= 0)
            dec[n++] = (unsigned char)((b & 15) << 4 | c >> 2);
        if (d >= 0)
            dec[n++] = (unsigned char)((c & 3) << 6 | d);
    }
    unsigned char *colon = memchr(dec, ':', n);
    if (!colon)
        return -1;
    size_t un = (size_t)(colon - dec), pn = n - un - 1;
    if (un == 0 || un >= ul || pn >= pl)
        return -1;
    for (size_t i = 0; i < un; i++)
        if (!islower(dec[i]) && !isdigit(dec[i]) && dec[i] != '-' && dec[i] != '_')
            return -1;
    for (size_t i = 0; i < pn; i++)
        if (colon[1 + i] < 0x20 || colon[1 + i] == 0x7f)
            return -1;
    memcpy(user, dec, un);
    user[un] = '\0';
    memcpy(pw, colon + 1, pn);
    pw[pn] = '\0';
    memset(dec, 0, sizeof dec);
    return 0;
}

/* ======================================================================================== units */

/* SI dimension exponents in the order of obix:Dimension: kg, m, sec, K, A, mol, cd */
struct unit {
    const char *name, *std, *symbol, *display;
    signed char dim[7];
    double scale, offset;
};

static const struct unit units[] = {
    { "degrees-celsius", "obix:units/celsius", "\xc2\xb0" "C", "degrees Celsius", { 0, 0, 0, 1, 0, 0, 0 }, 1, 273.15 },
    { "kilowatts", "obix:units/kilowatt", "kW", "kilowatt", { 1, 2, -3, 0, 0, 0, 0 }, 1000, 0 },
    { "percent", NULL, "%", "percent", { 0, 0, 0, 0, 0, 0, 0 }, 0.01, 0 },
    { "percent-relative-humidity", NULL, "%RH", "percent relative humidity", { 0 }, 0.01, 0 },
    { "kilowatt-hours", NULL, "kWh", "kilowatt hour", { 1, 2, -2, 0, 0, 0, 0 }, 3.6e6, 0 },
    { "megawatts", NULL, "MW", "megawatt", { 1, 2, -3, 0, 0, 0, 0 }, 1e6, 0 },
    { "volts", NULL, "V", "volt", { 1, 2, -3, 0, -1, 0, 0 }, 1, 0 },
    { "amperes", NULL, "A", "ampere", { 0, 0, 0, 0, 1, 0, 0 }, 1, 0 },
    { "hertz", NULL, "Hz", "hertz", { 0, 0, -1, 0, 0, 0, 0 }, 1, 0 },
    { "minutes", NULL, "min", "minute", { 0, 0, 1, 0, 0, 0, 0 }, 60, 0 },
    { "kilopascals", NULL, "kPa", "kilopascal", { 1, -1, -2, 0, 0, 0, 0 }, 1000, 0 },
    { "cubic-meters", NULL, "m\xc2\xb3", "cubic meter", { 0, 3, 0, 0, 0, 0, 0 }, 1, 0 },
    { "cubic-meters-per-hour", NULL, "m\xc2\xb3/h", "cubic meter per hour", { 0, 3, -1, 0, 0, 0, 0 }, 1.0 / 3600, 0 },
    { "watts-per-square-meter", NULL, "W/m\xc2\xb2", "watt per square meter", { 1, 0, -3, 0, 0, 0, 0 }, 1, 0 },
    { "micrograms-per-cubic-meter", NULL, "\xc2\xb5g/m\xc2\xb3", "microgram per cubic meter",
      { 1, -3, 0, 0, 0, 0, 0 }, 1e-9, 0 },
};
#define NUNITS (sizeof units / sizeof units[0])

static const struct unit *unit_of(const char *name)
{
    for (size_t i = 0; i < NUNITS; i++)
        if (!strcmp(units[i].name, name))
            return &units[i];
    return NULL;
}

/* ======================================================================================== server state */

struct witem {
    char href[HREF_MAX];    /* exactly as the client sent it */
    int idx;
    int sent;
    uint32_t seq;
    int status, has_value;
};

struct watch {
    int used;
    char id[24];
    char owner[64];
    unsigned lease_s;
    int64_t last_ms;
    int n;
    struct witem *items;
};

struct obix_server {
    pthread_mutex_t lock;
    struct obix_config cfg;
    struct obix_point *pts;
    int npts;
    struct obix_callbacks cb;
    struct watch *watches;
    int64_t boot_sec;
    int32_t boot_nsec;
};

/* per request */
struct ctx {
    struct obix_server *s;
    const char *user;
    enum obix_role role;
    char base[300];         /* "https://host" */
};

static int64_t now_ms(struct obix_server *s)
{
    if (s->cb.now_ms)
        return s->cb.now_ms(s->cb.ctx);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct obix_server *obix_server_new(const struct obix_config *cfg, const struct obix_point *pts, int npts,
                                    const struct obix_callbacks *cb)
{
    if (npts <= 0 || !cb || !cb->read || !cb->write || !cb->login)
        return NULL;
    struct obix_server *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->cfg = *cfg;
    if (!s->cfg.max_watches) s->cfg.max_watches = 16;
    if (!s->cfg.max_watch_items) s->cfg.max_watch_items = 64;
    if (!s->cfg.lease_default_s) s->cfg.lease_default_s = 60;
    if (!s->cfg.lease_max_s) s->cfg.lease_max_s = 3600;
    if (s->cfg.lease_default_s > s->cfg.lease_max_s) s->cfg.lease_default_s = s->cfg.lease_max_s;
    if (!s->cfg.server_name) s->cfg.server_name = "obix";
    if (!s->cfg.product_name) s->cfg.product_name = "obix";
    if (!s->cfg.product_version) s->cfg.product_version = "0";
    if (!s->cfg.product_url) s->cfg.product_url = "";
    if (!s->cfg.vendor_name) s->cfg.vendor_name = "";
    if (!s->cfg.tz) s->cfg.tz = "UTC";
    s->cb = *cb;
    s->npts = npts;
    s->pts = calloc((size_t)npts, sizeof *s->pts);
    s->watches = calloc(s->cfg.max_watches, sizeof *s->watches);
    if (!s->pts || !s->watches) {
        obix_server_free(s);
        return NULL;
    }
    memcpy(s->pts, pts, (size_t)npts * sizeof *pts);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    s->boot_sec = ts.tv_sec;
    s->boot_nsec = (int32_t)ts.tv_nsec;
    pthread_mutex_init(&s->lock, NULL);
    xmlInitParser();
    return s;
}

void obix_server_free(struct obix_server *s)
{
    if (!s)
        return;
    if (s->watches)
        for (unsigned i = 0; i < s->cfg.max_watches; i++)
            free(s->watches[i].items);
    free(s->watches);
    free(s->pts);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

/* ======================================================================================== XML out */

static void open_root(struct obix_buf *b, const char *tag, const struct ctx *c, const char *path, int root)
{
    buf_printf(b, "<%s", tag);
    if (root) {
        buf_attr(b, "xmlns", OBIX_NS);
        char href[700];
        snprintf(href, sizeof href, "%s/obix/%s", c->base, path);
        buf_attr(b, "href", href);
    } else {
        char href[600];
        snprintf(href, sizeof href, "/obix/%s", path);
        buf_attr(b, "href", href);
    }
}

static void abstime(char *out, size_t n, int64_t sec, int32_t nsec)
{
    time_t t = (time_t)sec;
    struct tm tm;
    gmtime_r(&t, &tm);
    char d[32];
    strftime(d, sizeof d, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(out, n, "%s.%03dZ", d, (int)(nsec / 1000000));
}

static void now_abstime(char *out, size_t n)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    abstime(out, n, ts.tv_sec, (int32_t)ts.tv_nsec);
}

static const char *status_name(enum obix_status st)
{
    static const char *const names[] = { "ok", "overridden", "unacked", "alarm", "unackedAlarm", "down", "fault",
                                         "disabled" };
    return (unsigned)st < sizeof names / sizeof names[0] ? names[st] : "fault";
}

static void num_text(char *out, size_t n, double v)
{
    snprintf(out, n, "%.10g", v);
}

static const char *unit_href(const struct obix_point *p, char *buf, size_t n)
{
    const struct unit *u = unit_of(p->units);
    if (!u)
        return NULL;
    if (u->std)
        return u->std;
    snprintf(buf, n, "/obix/units/%s/", u->name);
    return buf;
}

/* "<value> <symbol>", or "true"/"false" */
static void display_text(const struct obix_point *p, int has_value, double v, char *out, size_t n)
{
    if (!has_value) {
        snprintf(out, n, "{null}");
        return;
    }
    if (p->is_bool) {
        snprintf(out, n, "%s", v != 0 ? "true" : "false");
        return;
    }
    char num[40];
    num_text(num, sizeof num, v);
    const struct unit *u = unit_of(p->units);
    if (u)
        snprintf(out, n, "%s %s", num, u->symbol);
    else
        snprintf(out, n, "%s", num);
}

static void value_attrs(struct obix_buf *b, const struct obix_point *p, int has_value, double v)
{
    if (!has_value || !isfinite(v)) {
        buf_attr(b, "null", "true");
        return;
    }
    char num[40];
    if (p->is_bool)
        snprintf(num, sizeof num, "%s", v != 0 ? "true" : "false");
    else
        num_text(num, sizeof num, v);
    buf_attr(b, "val", num);
}

static void read_point(struct obix_server *s, int idx, struct obix_value *v)
{
    memset(v, 0, sizeof *v);
    if (s->cb.read(s->cb.ctx, idx, v) != 0) {
        memset(v, 0, sizeof *v);
        v->status = OBIX_ST_DOWN;
    }
    if (v->has_value && !isfinite(v->value))
        v->has_value = 0;
}

/* One point. href_override: the exact href to put on the element (watches), else the point's own URL. */
static void write_point(struct obix_buf *b, const struct ctx *c, int idx, const struct obix_value *v, int root,
                        const char *href_override, const char *name_override)
{
    const struct obix_point *p = &c->s->pts[idx];
    const char *tag = p->is_bool ? "bool" : "real";
    char path[160], ubuf[96], disp[96];
    snprintf(path, sizeof path, "points/%s/", p->path);
    buf_printf(b, "<%s", tag);
    if (root)
        buf_attr(b, "xmlns", OBIX_NS);
    if (href_override) {
        buf_attr(b, "href", href_override);
    } else {
        char href[700];
        snprintf(href, sizeof href, "%s/obix/%s", root ? c->base : "", path);
        buf_attr(b, "href", href);
    }
    buf_attr(b, "is", p->writable ? "obix:Point obix:WritablePoint" : "obix:Point");
    const char *slash = strrchr(p->path, '/');
    buf_attr(b, "name", name_override ? name_override : slash ? slash + 1 : p->path);
    if (name_override && !strcmp(name_override, "out"))
        buf_attr(b, "displayName", "Out"); /* as Niagara names the slot; obix-js tells reads from writes by it */
    else if (p->display_name[0])
        buf_attr(b, "displayName", p->display_name);
    display_text(p, v->has_value, v->value, disp, sizeof disp);
    buf_attr(b, "display", disp);
    value_attrs(b, p, v->has_value, v->value);
    const char *uh = p->is_bool ? NULL : unit_href(p, ubuf, sizeof ubuf);
    if (uh)
        buf_attr(b, "unit", uh);
    if (!p->is_bool && isfinite(p->min)) {
        char n[40];
        num_text(n, sizeof n, p->min);
        buf_attr(b, "min", n);
    }
    if (!p->is_bool && isfinite(p->max)) {
        char n[40];
        num_text(n, sizeof n, p->max);
        buf_attr(b, "max", n);
    }
    if (v->status != OBIX_ST_OK)
        buf_attr(b, "status", status_name(v->status));
    if (p->writable)
        buf_attr(b, "writable", "true");
    buf_str(b, ">");

    /* out: the effective value (Niagara-style slot); display carries the status as Niagara does */
    char sdisp[140];
    snprintf(sdisp, sizeof sdisp, "%s {%s}", disp, status_name(v->status));
    buf_printf(b, "<%s name=\"out\" displayName=\"Out\"", tag);
    char href[200];
    snprintf(href, sizeof href, "/obix/%sout/", path);
    buf_attr(b, "href", href);
    value_attrs(b, p, v->has_value, v->value);
    buf_attr(b, "display", v->has_value ? sdisp : "{null}");
    if (uh)
        buf_attr(b, "unit", uh);
    if (v->status != OBIX_ST_OK)
        buf_attr(b, "status", status_name(v->status));
    buf_str(b, "/>");

    if (p->writable) {
        /* the priority array (BACnet), 1 highest; "fallback" = relinquish default, not known here */
        for (int i = 0; i < OBIX_PRIORITIES; i++) {
            int set = v->has_pa && (v->pa_set >> i & 1u);
            char nm[16], d[96];
            snprintf(nm, sizeof nm, "in%d", i + 1);
            buf_printf(b, "<%s", tag);
            buf_attr(b, "name", nm);
            value_attrs(b, p, set, set ? v->pa[i] : 0);
            display_text(p, set, set ? v->pa[i] : 0, d, sizeof d);
            buf_attr(b, "display", d);
            buf_str(b, "/>");
        }
        buf_printf(b, "<%s name=\"fallback\" null=\"true\" display=\"{null}\"/>", tag);
    } else if (!p->is_bool && (isfinite(p->min) || isfinite(p->max))) {
        /* read-only numbers: limits as slots too, so Niagara-style clients see more than one slot */
        double lim[2] = { p->min, p->max };
        const char *nm[2] = { "min", "max" };
        for (int i = 0; i < 2; i++) {
            char d[96];
            int ok = isfinite(lim[i]);
            display_text(p, ok, lim[i], d, sizeof d);
            buf_printf(b, "<real name=\"%s\"", nm[i]);
            value_attrs(b, p, ok, lim[i]);
            buf_attr(b, "display", d);
            buf_str(b, "/>");
        }
    }
    if (v->ts_sec) {
        char t[48];
        abstime(t, sizeof t, v->ts_sec, v->ts_nsec);
        buf_printf(b, "<abstime name=\"timestamp\" val=\"%s\"/>", t);
    }
    if (p->writable) {
        buf_printf(b, "<op name=\"writePoint\" href=\"/obix/%swritePoint/\" in=\"obix:WritePointIn\" out=\"obix:Point\"/>",
                   path);
        buf_printf(b, "<op name=\"set\" href=\"/obix/%sset/\" in=\"obix:%s\" out=\"obix:Point\"/>", path, tag);
        buf_printf(b, "<op name=\"auto\" href=\"/obix/%sauto/\" in=\"obix:Nil\" out=\"obix:Point\"/>", path);
    }
    buf_printf(b, "</%s>", tag);
}

static void write_err(struct obix_buf *b, const struct ctx *c, const char *contract, const char *path,
                      const char *href_exact, const char *display)
{
    buf_str(b, "<err");
    buf_attr(b, "xmlns", OBIX_NS);
    if (href_exact) {
        buf_attr(b, "href", href_exact);
    } else {
        char href[700];
        snprintf(href, sizeof href, "%s/obix/%s", c->base, path);
        buf_attr(b, "href", href);
    }
    if (contract) /* CS01 defines obix:BadUriErr, obix:UnsupportedErr and obix:PermissionErr; others are plain err */
        buf_attr(b, "is", contract);
    buf_attr(b, "display", display);
    buf_str(b, "/>");
}

static void write_nil(struct obix_buf *b)
{
    buf_printf(b, "<obj xmlns=\"%s\" is=\"obix:Nil\" null=\"true\"/>", OBIX_NS);
}

/* ======================================================================================== XML in */

static const char *lname(xmlNodePtr n)
{
    return n && n->type == XML_ELEMENT_NODE ? (const char *)n->name : "";
}

/* an attribute, namespace ignored */
static const char *attr(xmlNodePtr n, const char *name, char *buf, size_t len)
{
    for (xmlAttrPtr a = n ? n->properties : NULL; a; a = a->next) {
        if (strcmp((const char *)a->name, name))
            continue;
        xmlChar *v = xmlNodeListGetString(n->doc, a->children, 1);
        snprintf(buf, len, "%s", v ? (const char *)v : "");
        xmlFree(v);
        return buf;
    }
    return NULL;
}

static xmlNodePtr first_elem(xmlNodePtr n)
{
    for (; n; n = n->next)
        if (n->type == XML_ELEMENT_NODE)
            return n;
    return NULL;
}

static xmlDocPtr parse_body(const struct obix_request *rq)
{
    if (!rq->body || rq->content_length == 0)
        return NULL;
    int opts = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NOCDATA;
#ifdef XML_PARSE_NO_XXE
    opts |= XML_PARSE_NO_XXE;
#endif
    xmlDocPtr d = xmlReadMemory(rq->body, (int)rq->content_length, "request.xml", NULL, opts);
    if (d && (d->intSubset || d->extSubset)) { /* the encoding forbids a DOCTYPE; refuse any DTD */
        xmlFreeDoc(d);
        return NULL;
    }
    return d;
}

/* the value to write from an input object: the element itself if it has val/null, else its "value" child
 * (obix:WritePointIn), else its first child with val/null. Fills text ("21.5", "true", "null"); 0 on success. */
static int value_from(xmlNodePtr in, const struct obix_point *p, char *text, size_t n)
{
    char a[96];
    xmlNodePtr e = NULL;
    if (in && (attr(in, "val", a, sizeof a) || attr(in, "null", a, sizeof a)))
        e = in;
    for (xmlNodePtr k = in ? first_elem(in->children) : NULL; !e && k; k = first_elem(k->next))
        if (attr(k, "name", a, sizeof a) && !strcmp(a, "value"))
            e = k;
    for (xmlNodePtr k = in ? first_elem(in->children) : NULL; !e && k; k = first_elem(k->next))
        if (attr(k, "val", a, sizeof a) || attr(k, "null", a, sizeof a))
            e = k;
    if (!e)
        return -1;
    if (attr(e, "null", a, sizeof a) && !strcmp(a, "true")) {
        snprintf(text, n, "null");
        return 0;
    }
    if (!attr(e, "val", a, sizeof a))
        return -1;
    const char *t = lname(e);
    if (p->is_bool) {
        if (strcmp(t, "bool") || (strcmp(a, "true") && strcmp(a, "false")))
            return -1;
        snprintf(text, n, "%s", a[0] == 't' ? "true" : "false");
        return 0;
    }
    if (strcmp(t, "real") && strcmp(t, "int"))
        return -1;
    char *endp;
    double v = strtod(a, &endp);
    if (endp == a || *endp || !isfinite(v))
        return -1;
    snprintf(text, n, "%.17g", v);
    return 0;
}

/* xs:duration as used for reltime: [-]P[nD][T[nH][nM][n[.n]S]] -> seconds; -1 if malformed */
static double duration(const char *s)
{
    if (*s++ != 'P')
        return -1;
    double total = 0;
    int in_time = 0, any = 0;
    while (*s) {
        if (*s == 'T') {
            if (in_time)
                return -1;
            in_time = 1;
            s++;
            continue;
        }
        char *e;
        double v = strtod(s, &e);
        if (e == s || v < 0 || !isfinite(v))
            return -1;
        double mult = !in_time && *e == 'D' ? 86400 : in_time && *e == 'H' ? 3600 : in_time && *e == 'M' ? 60
                    : in_time && *e == 'S' ? 1 : -1;
        if (mult < 0)
            return -1;
        total += v * mult;
        any = 1;
        s = e + 1;
    }
    return any ? total : -1;
}

/* ======================================================================================== addressing */

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "/obix/a/b/" -> segs; returns the number of segments, -1 if the path is not under /obix or is malformed.
 * Niagara escapes characters of slot names as $xx (hex), e.g. "supply$2dair" for "supply-air" (VOLTTRON's oBIX
 * driver does too); they are decoded here, and a decoded character must be a letter, digit, '-', '_' or '~'. */
static int split(const char *target, char segs[MAX_SEGS][100])
{
    if (strncmp(target, "/obix", 5) || (target[5] && target[5] != '/'))
        return -1;
    int n = 0;
    const char *p = target + 5;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        if (n == MAX_SEGS)
            return -1;
        size_t l = 0;
        while (*p && *p != '/') {
            int ch = (unsigned char)*p++;
            if (ch == '$') {
                int hi = hexval((unsigned char)p[0]), lo = hi < 0 ? -1 : hexval((unsigned char)p[1]);
                if (lo < 0)
                    return -1;
                ch = hi << 4 | lo;
                p += 2;
                if (!isalnum(ch) && ch != '-' && ch != '_' && ch != '~')
                    return -1;
            }
            if (l + 1 >= 100)
                return -1;
            segs[n][l++] = (char)ch;
        }
        segs[n][l] = '\0';
        n++;
    }
    return n;
}

/* "points", or "config" as Niagara stations call the root of their component tree (clients such as obix-js read
 * <station>/obix/config/<path>/out/), so both name the same points */
static int points_root(const char *seg)
{
    return !strcmp(seg, "points") || !strcmp(seg, "config");
}

static int find_point(struct obix_server *s, const char *eq, const char *pt)
{
    char path[200];
    snprintf(path, sizeof path, "%s/%s", eq, pt);
    for (int i = 0; i < s->npts; i++)
        if (!strcmp(s->pts[i].path, path))
            return i;
    return -1;
}

/* an href from a client (absolute URL, or path) -> point index; -1 if it is not a point (or its out slot) */
static int href_point(struct obix_server *s, const char *href)
{
    const char *p = href;
    const char *scheme = strstr(href, "://");
    if (scheme) {
        p = strchr(scheme + 3, '/');
        if (!p)
            return -1;
    }
    if (strlen(p) > OBIX_MAX_TARGET || !target_ok(p))
        return -1;
    char segs[MAX_SEGS][100];
    int n = split(p, segs);
    if ((n == 3 || (n == 4 && !strcmp(segs[3], "out"))) && points_root(segs[0]))
        return find_point(s, segs[1], segs[2]);
    return -1;
}

/* the path part of an href from a client, for batch requests; NULL if not usable */
static const char *href_path(const char *href, char *out, size_t n)
{
    const char *p = href;
    const char *scheme = strstr(href, "://");
    if (scheme && !(p = strchr(scheme + 3, '/')))
        return NULL;
    if (strlen(p) >= n || !target_ok(p))
        return NULL;
    snprintf(out, n, "%s", p);
    return out;
}

/* ======================================================================================== watches */

static void watch_free(struct watch *w)
{
    free(w->items);
    memset(w, 0, sizeof *w);
}

static void expire_watches(struct obix_server *s)
{
    int64_t now = now_ms(s);
    for (unsigned i = 0; i < s->cfg.max_watches; i++) {
        struct watch *w = &s->watches[i];
        if (w->used && now - w->last_ms > (int64_t)w->lease_s * 1000)
            watch_free(w);
    }
}

static struct watch *find_watch(struct ctx *c, const char *id)
{
    for (unsigned i = 0; i < c->s->cfg.max_watches; i++) {
        struct watch *w = &c->s->watches[i];
        if (w->used && !strcmp(w->id, id) && !strcmp(w->owner, c->user))
            return w;
    }
    return NULL;
}

static void write_watch(struct obix_buf *b, struct ctx *c, struct watch *w)
{
    /* hrefs are absolute URLs here: some clients (obix-js) append an op's href to their base URL. bufferDelay,
     * maxBufferedEvents and bufferPolicy are left to the obix:Watch contract (null there; only push watches use
     * them), and one reltime keeps such clients from seeing a list. */
    char path[64], abs[400];
    snprintf(path, sizeof path, "watchService/%s/", w->id);
    snprintf(abs, sizeof abs, "%s/obix/%s", c->base, path);
    open_root(b, "obj", c, path, 1);
    buf_printf(b, " is=\"obix:Watch\"><reltime name=\"lease\" href=\"%slease/\" min=\"PT0S\" max=\"PT%uS\" "
                  "val=\"PT%uS\" writable=\"true\"/>",
               abs, c->s->cfg.lease_max_s, w->lease_s);
    static const char *const ops[][3] = {
        { "add", "obix:WatchIn", "obix:WatchOut" }, { "remove", "obix:WatchIn", "obix:Nil" },
        { "pollChanges", "obix:Nil", "obix:WatchOut" }, { "pollRefresh", "obix:Nil", "obix:WatchOut" },
        { "delete", "obix:Nil", "obix:Nil" },
    };
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
        buf_printf(b, "<op name=\"%s\" href=\"%s%s/\" in=\"%s\" out=\"%s\"/>", ops[i][0], abs, ops[i][0], ops[i][1],
                   ops[i][2]);
    buf_str(b, "</obj>");
}

static void watch_out_begin(struct obix_buf *b)
{
    buf_printf(b, "<obj xmlns=\"%s\" is=\"obix:WatchOut\"><list name=\"values\" of=\"obix:obj\">", OBIX_NS);
}

static void watch_out_end(struct obix_buf *b)
{
    buf_str(b, "</list></obj>");
}

static void item_value(struct obix_buf *b, struct ctx *c, struct witem *it, const struct obix_value *v)
{
    write_point(b, c, it->idx, v, 0, it->href, NULL);
    it->sent = 1;
    it->seq = v->seq;
    it->status = v->status;
    it->has_value = v->has_value;
}

/* the uri values of a WatchIn ("hrefs" list), in document order */
static int watch_in(xmlNodePtr in, char (*out)[HREF_MAX], int max)
{
    int n = 0;
    for (xmlNodePtr k = in ? first_elem(in->children) : NULL; k; k = first_elem(k->next)) {
        if (!strcmp(lname(k), "list")) {
            n += watch_in(k, out + n, max - n);
            continue;
        }
        char a[HREF_MAX];
        if (n < max && !strcmp(lname(k), "uri") && attr(k, "val", a, sizeof a) && strlen(a) < HREF_MAX - 1)
            snprintf(out[n++], HREF_MAX, "%s", a);
    }
    return n;
}

static void watch_op(struct obix_buf *b, struct ctx *c, struct watch *w, const char *op, xmlNodePtr in,
                     const char *path)
{
    struct obix_server *s = c->s;
    if (!strcmp(op, "delete")) {
        watch_free(w);
        write_nil(b);
        return;
    }
    if (!strcmp(op, "add") || !strcmp(op, "remove")) {
        int max = (int)s->cfg.max_watch_items;
        char (*hrefs)[HREF_MAX] = calloc((size_t)max + 1, HREF_MAX);
        if (!hrefs) {
            write_err(b, c, NULL, path, NULL, "out of memory");
            return;
        }
        int n = in ? watch_in(in, hrefs, max + 1) : 0;
        if (n > max) {
            write_err(b, c, NULL, path, NULL, "too many hrefs in one request");
            free(hrefs);
            return;
        }
        if (!strcmp(op, "remove")) {
            for (int i = 0; i < n; i++)
                for (int j = 0; j < w->n; j++)
                    if (!strcmp(w->items[j].href, hrefs[i])) {
                        w->items[j] = w->items[--w->n];
                        break;
                    }
            write_nil(b);
            free(hrefs);
            return;
        }
        watch_out_begin(b);
        for (int i = 0; i < n; i++) {
            int idx = href_point(s, hrefs[i]);
            if (idx < 0) {
                buf_str(b, "<err is=\"obix:BadUriErr\"");
                buf_attr(b, "href", hrefs[i]);
                buf_str(b, " display=\"not a point\"/>");
                continue;
            }
            struct witem *it = NULL;
            for (int j = 0; j < w->n && !it; j++)
                if (!strcmp(w->items[j].href, hrefs[i]))
                    it = &w->items[j];
            if (!it) {
                if (w->n >= max) {
                    buf_str(b, "<err");
                    buf_attr(b, "href", hrefs[i]);
                    buf_str(b, " display=\"watch is full\"/>");
                    continue;
                }
                it = &w->items[w->n++];
                memset(it, 0, sizeof *it);
                snprintf(it->href, sizeof it->href, "%s", hrefs[i]);
                it->idx = idx;
            }
            struct obix_value v;
            read_point(s, idx, &v);
            item_value(b, c, it, &v);
        }
        watch_out_end(b);
        free(hrefs);
        return;
    }
    int refresh = !strcmp(op, "pollRefresh");
    if (refresh || !strcmp(op, "pollChanges")) {
        watch_out_begin(b);
        for (int j = 0; j < w->n; j++) {
            struct witem *it = &w->items[j];
            struct obix_value v;
            read_point(s, it->idx, &v);
            if (refresh || !it->sent || v.seq != it->seq || (int)v.status != it->status ||
                v.has_value != it->has_value)
                item_value(b, c, it, &v);
        }
        watch_out_end(b);
        return;
    }
    write_err(b, c, "obix:BadUriErr", path, NULL, "no such operation");
}

static void watch_make(struct obix_buf *b, struct ctx *c, const char *path)
{
    struct obix_server *s = c->s;
    struct watch *w = NULL;
    for (unsigned i = 0; i < s->cfg.max_watches && !w; i++)
        if (!s->watches[i].used)
            w = &s->watches[i];
    if (!w) {
        write_err(b, c, NULL, path, NULL, "too many watches");
        return;
    }
    unsigned char rnd[8];
    w->items = calloc(s->cfg.max_watch_items, sizeof *w->items);
    if (!w->items || RAND_bytes(rnd, sizeof rnd) != 1) {
        free(w->items);
        w->items = NULL;
        write_err(b, c, NULL, path, NULL, "cannot make a watch");
        return;
    }
    w->used = 1;
    snprintf(w->id, sizeof w->id, "w");
    for (size_t i = 0; i < sizeof rnd; i++)
        snprintf(w->id + 1 + 2 * i, 3, "%02x", rnd[i]);
    snprintf(w->owner, sizeof w->owner, "%s", c->user);
    w->lease_s = s->cfg.lease_default_s;
    w->last_ms = now_ms(s);
    w->n = 0;
    write_watch(b, c, w);
}

/* ======================================================================================== handlers */

static void lobby(struct obix_buf *b, struct ctx *c)
{
    open_root(b, "obj", c, "", 1);
    buf_str(b, " is=\"obix:Lobby\">"
               "<ref name=\"about\" href=\"/obix/about/\" is=\"obix:About\"/>"
               "<op name=\"batch\" href=\"/obix/batch/\" in=\"obix:BatchIn\" out=\"obix:BatchOut\"/>"
               "<ref name=\"watchService\" href=\"/obix/watchService/\" is=\"obix:WatchService\"/>"
               "<list name=\"tagspaces\" of=\"obix:uri\"/>"
               "<list name=\"encodings\" of=\"obix:str\"><str val=\"text/xml\"/></list>"
               "<list name=\"bindings\" of=\"obix:str\"><str val=\"http\"/></list>"
               "<ref name=\"points\" href=\"/obix/points/\" displayName=\"Points\"/>"
               "<ref name=\"units\" href=\"/obix/units/\" displayName=\"Units\"/>"
               "</obj>");
}

static void about(struct obix_buf *b, struct ctx *c)
{
    const struct obix_config *g = &c->s->cfg;
    char now[48], boot[48];
    now_abstime(now, sizeof now);
    abstime(boot, sizeof boot, c->s->boot_sec, c->s->boot_nsec);
    open_root(b, "obj", c, "about/", 1);
    buf_str(b, " is=\"obix:About\"><str name=\"obixVersion\" val=\"1.1\"/>");
    buf_str(b, "<str name=\"serverName\"");
    buf_attr(b, "val", g->server_name);
    buf_printf(b, "/><abstime name=\"serverTime\" val=\"%s\"/><abstime name=\"serverBootTime\" val=\"%s\"/>", now,
               boot);
    buf_str(b, "<str name=\"vendorName\"");
    buf_attr(b, "val", g->vendor_name);
    buf_str(b, "/><uri name=\"vendorUrl\"");
    buf_attr(b, "val", g->product_url);
    buf_str(b, "/><str name=\"productName\"");
    buf_attr(b, "val", g->product_name);
    buf_str(b, "/><str name=\"productVersion\"");
    buf_attr(b, "val", g->product_version);
    buf_str(b, "/><uri name=\"productUrl\"");
    buf_attr(b, "val", g->product_url);
    buf_str(b, "/><str name=\"tz\"");
    buf_attr(b, "val", g->tz);
    buf_str(b, "/></obj>");
}

static void points_index(struct obix_buf *b, struct ctx *c)
{
    open_root(b, "obj", c, "points/", 1);
    buf_str(b, ">");
    for (int i = 0; i < c->s->npts; i++) {
        const char *path = c->s->pts[i].path, *slash = strchr(path, '/');
        size_t l = slash ? (size_t)(slash - path) : strlen(path);
        int seen = 0;
        for (int j = 0; j < i && !seen; j++)
            seen = !strncmp(c->s->pts[j].path, path, l) && c->s->pts[j].path[l] == '/';
        if (seen)
            continue;
        char eq[100];
        snprintf(eq, sizeof eq, "%.*s", (int)l, path);
        buf_str(b, "<ref");
        buf_attr(b, "name", eq);
        char href[160];
        snprintf(href, sizeof href, "/obix/points/%s/", eq);
        buf_attr(b, "href", href);
        buf_attr(b, "display", eq);
        buf_str(b, "/>");
    }
    buf_str(b, "</obj>");
}

static int equipment(struct obix_buf *b, struct ctx *c, const char *eq)
{
    size_t l = strlen(eq);
    int any = 0;
    for (int i = 0; i < c->s->npts; i++) {
        const struct obix_point *p = &c->s->pts[i];
        if (strncmp(p->path, eq, l) || p->path[l] != '/')
            continue;
        if (!any) {
            char path[160];
            snprintf(path, sizeof path, "points/%s/", eq);
            open_root(b, "obj", c, path, 1);
            buf_str(b, ">");
            any = 1;
        }
        buf_str(b, "<ref");
        buf_attr(b, "name", p->path + l + 1);
        char href[200];
        snprintf(href, sizeof href, "/obix/points/%s/", p->path);
        buf_attr(b, "href", href);
        buf_attr(b, "is", p->writable ? "obix:Point obix:WritablePoint" : "obix:Point");
        if (p->display_name[0])
            buf_attr(b, "displayName", p->display_name);
        buf_str(b, "/>");
    }
    if (any)
        buf_str(b, "</obj>");
    return any;
}

static void unit_obj(struct obix_buf *b, struct ctx *c, const struct unit *u)
{
    static const char *const dims[7] = { "kg", "m", "sec", "K", "A", "mol", "cd" };
    char path[96];
    snprintf(path, sizeof path, "units/%s/", u->name);
    open_root(b, "obj", c, path, 1);
    buf_str(b, " is=\"obix:Unit\"");
    buf_attr(b, "display", u->display);
    buf_str(b, "><str name=\"symbol\"");
    buf_attr(b, "val", u->symbol);
    buf_str(b, "/><obj name=\"dimension\" is=\"obix:Dimension\">");
    for (int i = 0; i < 7; i++)
        if (u->dim[i])
            buf_printf(b, "<int name=\"%s\" val=\"%d\"/>", dims[i], u->dim[i]);
    char n[40];
    num_text(n, sizeof n, u->scale);
    buf_printf(b, "</obj><real name=\"scale\" val=\"%s\"/>", n);
    num_text(n, sizeof n, u->offset);
    buf_printf(b, "<real name=\"offset\" val=\"%s\"/></obj>", n);
}

static void units_index(struct obix_buf *b, struct ctx *c)
{
    open_root(b, "obj", c, "units/", 1);
    buf_str(b, ">");
    for (size_t i = 0; i < NUNITS; i++) {
        if (units[i].std)
            continue;
        buf_str(b, "<ref");
        buf_attr(b, "name", units[i].name);
        char href[120];
        snprintf(href, sizeof href, "/obix/units/%s/", units[i].name);
        buf_attr(b, "href", href);
        buf_attr(b, "is", "obix:Unit");
        buf_attr(b, "display", units[i].display);
        buf_str(b, "/>");
    }
    buf_str(b, "</obj>");
}

/* a write to point idx: text from the input object, or "null" for auto */
static void point_write(struct obix_buf *b, struct ctx *c, int idx, xmlNodePtr in, int relinquish, const char *path)
{
    const struct obix_point *p = &c->s->pts[idx];
    if (!p->writable) {
        write_err(b, c, "obix:PermissionErr", path, NULL, "point is not writable");
        return;
    }
    if (c->role != OBIX_ROLE_WRITE) {
        write_err(b, c, "obix:PermissionErr", path, NULL, "user may only read");
        return;
    }
    char text[64];
    if (relinquish)
        snprintf(text, sizeof text, "null");
    else if (value_from(in, p, text, sizeof text) != 0) {
        write_err(b, c, NULL, path, NULL,
                  p->is_bool ? "expected a bool with val true or false (or null=\"true\")"
                             : "expected a real or int with a finite val (or null=\"true\")");
        return;
    }
    char why[128] = "";
    enum obix_werr e = c->s->cb.write(c->s->cb.ctx, idx, c->user, text, why, sizeof why);
    if (e != OBIX_W_OK) {
        write_err(b, c, e == OBIX_W_PERMISSION ? "obix:PermissionErr" : NULL, path, NULL,
                  why[0] ? why : e == OBIX_W_RANGE ? "value out of range" : "write failed");
        return;
    }
    struct obix_value v;
    read_point(c->s, idx, &v);
    write_point(b, c, idx, &v, 1, NULL, NULL);
}

static void dispatch(struct obix_buf *b, struct ctx *c, const char *method, const char *target, xmlNodePtr in,
                     int depth);

/* obix:BatchIn: a list of obix:Read / obix:Write / obix:Invoke uris -> obix:BatchOut */
static void batch(struct obix_buf *b, struct ctx *c, xmlNodePtr in)
{
    buf_printf(b, "<list xmlns=\"%s\" is=\"obix:BatchOut\" of=\"obix:obj\">", OBIX_NS);
    int n = 0;
    for (xmlNodePtr k = in ? first_elem(in->children) : NULL; k; k = first_elem(k->next)) {
        if (strcmp(lname(k), "uri"))
            continue;
        char is[200], val[HREF_MAX], path[OBIX_MAX_TARGET + 1];
        if (++n > MAX_BATCH) {
            write_err(b, c, NULL, "batch/", NULL, "too many requests in one batch");
            break;
        }
        if (!attr(k, "is", is, sizeof is) || !attr(k, "val", val, sizeof val) ||
            !href_path(val, path, sizeof path)) {
            write_err(b, c, "obix:BadUriErr", "batch/", NULL, "batch item needs is and a usable val");
            continue;
        }
        xmlNodePtr arg = NULL;
        char nm[16];
        for (xmlNodePtr a = first_elem(k->children); a && !arg; a = first_elem(a->next))
            if (attr(a, "name", nm, sizeof nm) && !strcmp(nm, "in"))
                arg = a;
        if (strstr(is, "obix:Read"))
            dispatch(b, c, "GET", path, NULL, 1);
        else if (strstr(is, "obix:Write"))
            dispatch(b, c, "PUT", path, arg, 1);
        else if (strstr(is, "obix:Invoke"))
            dispatch(b, c, "POST", path, arg, 1);
        else
            write_err(b, c, "obix:UnsupportedErr", "batch/", NULL, "batch item is not obix:Read, Write or Invoke");
    }
    buf_str(b, "</list>");
}

static void dispatch(struct obix_buf *b, struct ctx *c, const char *method, const char *target, xmlNodePtr in,
                     int depth)
{
    struct obix_server *s = c->s;
    char segs[MAX_SEGS][100];
    int n = split(target, segs);
    char path[OBIX_MAX_TARGET + 2];
    snprintf(path, sizeof path, "%s", n >= 0 ? target + 6 - (target[5] == '\0') : "");
    if (path[0] && path[strlen(path) - 1] != '/')
        strncat(path, "/", sizeof path - strlen(path) - 1);
    int get = !strcmp(method, "GET"), put = !strcmp(method, "PUT"), post = !strcmp(method, "POST");
    if (n < 0) {
        write_err(b, c, "obix:BadUriErr", "", NULL, "not an oBIX path");
        return;
    }
#define SEG(i, s) (n > (i) && !strcmp(segs[i], s))
    if (n == 0) {
        if (get) lobby(b, c);
        else write_err(b, c, "obix:UnsupportedErr", path, NULL, "the lobby can only be read");
        return;
    }
    if (n == 1 && SEG(0, "about")) {
        if (get) about(b, c);
        else write_err(b, c, "obix:UnsupportedErr", path, NULL, "about can only be read");
        return;
    }
    if (n == 1 && SEG(0, "batch")) {
        if (post && depth == 0) batch(b, c, in);
        else write_err(b, c, "obix:UnsupportedErr", path, NULL, depth ? "no batch inside a batch" : "invoke batch with POST");
        return;
    }
    if (SEG(0, "units")) {
        const struct unit *u = n == 2 ? unit_of(segs[1]) : NULL;
        if (n == 1 && get) units_index(b, c);
        else if (u && !u->std && get) unit_obj(b, c, u);
        else write_err(b, c, "obix:BadUriErr", path, NULL, "no such unit");
        return;
    }
    if (n > 0 && points_root(segs[0])) {
        if (n == 1) {
            if (get) points_index(b, c);
            else write_err(b, c, "obix:UnsupportedErr", path, NULL, "the point index can only be read");
            return;
        }
        if (n == 2) {
            if (!get || !equipment(b, c, segs[1]))
                write_err(b, c, "obix:BadUriErr", path, NULL, "no such equipment");
            return;
        }
        int idx = find_point(s, segs[1], segs[2]);
        if (idx < 0 || n > 4) {
            write_err(b, c, "obix:BadUriErr", path, NULL, "no such point");
            return;
        }
        if (n == 3) {
            if (get) {
                struct obix_value v;
                read_point(s, idx, &v);
                write_point(b, c, idx, &v, 1, NULL, NULL);
            } else if (put || post) {
                /* PUT per the REST binding; POST of a value to the point itself as Niagara and VOLTTRON's driver do */
                point_write(b, c, idx, in, 0, path);
            } else {
                write_err(b, c, "obix:UnsupportedErr", path, NULL, "read a point with GET, write it with PUT");
            }
            return;
        }
        const char *op = segs[3];
        if (!strcmp(op, "out")) {
            struct obix_value v;
            read_point(s, idx, &v);
            if (get) {
                char href[sizeof c->base + sizeof path + 8];
                snprintf(href, sizeof href, "%s/obix/%s", c->base, path);
                write_point(b, c, idx, &v, 1, href, "out");
            } else {
                write_err(b, c, "obix:UnsupportedErr", path, NULL, "out can only be read");
            }
            return;
        }
        if (!strcmp(op, "writePoint") || !strcmp(op, "set") || !strcmp(op, "auto")) {
            if (post && s->pts[idx].writable)
                point_write(b, c, idx, in, !strcmp(op, "auto"), path);
            else if (!s->pts[idx].writable)
                write_err(b, c, "obix:BadUriErr", path, NULL, "point is not writable");
            else
                write_err(b, c, "obix:UnsupportedErr", path, NULL, "invoke an operation with POST");
            return;
        }
        write_err(b, c, "obix:BadUriErr", path, NULL, "no such point member");
        return;
    }
    if (SEG(0, "watchService")) {
        expire_watches(s);
        if (n == 1) {
            if (get) {
                open_root(b, "obj", c, "watchService/", 1);
                buf_str(b, " is=\"obix:WatchService\"><op name=\"make\" href=\"/obix/watchService/make/\" "
                           "in=\"obix:Nil\" out=\"obix:Watch\"/></obj>");
            } else {
                write_err(b, c, "obix:UnsupportedErr", path, NULL, "the watch service can only be read");
            }
            return;
        }
        if (n == 2 && SEG(1, "make")) {
            if (post) watch_make(b, c, path);
            else write_err(b, c, "obix:UnsupportedErr", path, NULL, "invoke make with POST");
            return;
        }
        struct watch *w = find_watch(c, segs[1]);
        if (!w || n > 3) {
            write_err(b, c, "obix:BadUriErr", path, NULL, "no such watch (expired or deleted?)");
            return;
        }
        w->last_ms = now_ms(s);
        if (n == 2) {
            if (get) write_watch(b, c, w);
            else write_err(b, c, "obix:UnsupportedErr", path, NULL, "a watch can only be read");
            return;
        }
        if (SEG(2, "lease")) {
            if (put) {
                char a[64];
                xmlNodePtr e = in;
                double secs = -1;
                if (e && attr(e, "val", a, sizeof a)) {
                    if (!strcmp(lname(e), "reltime")) {
                        secs = duration(a);
                    } else if (!strcmp(lname(e), "real") || !strcmp(lname(e), "int")) {
                        char *endp; /* a number: milliseconds (obix-js sends <real val="5000"/>) */
                        double ms = strtod(a, &endp);
                        secs = endp != a && !*endp && isfinite(ms) && ms >= 0 ? ms / 1000 : -1;
                    }
                }
                if (secs < 0) {
                    write_err(b, c, NULL, path, NULL, "expected a reltime with a val such as PT60S");
                    return;
                }
                if (secs < 1) secs = 1;
                if (secs > s->cfg.lease_max_s) secs = s->cfg.lease_max_s;
                w->lease_s = (unsigned)secs;
            } else if (!get) {
                write_err(b, c, "obix:UnsupportedErr", path, NULL, "read the lease with GET, write it with PUT");
                return;
            }
            char p2[64];
            snprintf(p2, sizeof p2, "watchService/%s/lease/", w->id);
            open_root(b, "reltime", c, p2, 1);
            buf_printf(b, " name=\"lease\" min=\"PT0S\" max=\"PT%uS\" val=\"PT%uS\" writable=\"true\"/>",
                       s->cfg.lease_max_s, w->lease_s);
            return;
        }
        if (post) watch_op(b, c, w, segs[2], in, path);
        else write_err(b, c, "obix:UnsupportedErr", path, NULL, "invoke a watch operation with POST");
        return;
    }
#undef SEG
    write_err(b, c, "obix:BadUriErr", path, NULL, "no such object");
}

void obix_server_handle(struct obix_server *s, const struct obix_request *rq, const char *scheme,
                        struct obix_buf *out, struct obix_result *res)
{
    memset(res, 0, sizeof *res);
    res->keep_alive = rq->keep_alive;
    static const char challenge[] = "WWW-Authenticate: Basic realm=\"obix\", charset=\"UTF-8\"\r\n";
    static const char need[] = "401 Unauthorized: log in with HTTP Basic\n";
    char user[64], pw[256];
    if (!rq->auth[0]) {
        http_reply(out, 401, "text/plain; charset=utf-8", challenge, need, sizeof need - 1, rq->keep_alive);
        return;
    }
    enum obix_role role = OBIX_ROLE_NONE;
    if (basic_auth(rq->auth, user, sizeof user, pw, sizeof pw) == 0)
        role = s->cb.login(s->cb.ctx, user, pw);
    memset(pw, 0, sizeof pw);
    if (role == OBIX_ROLE_NONE) {
        res->auth_failed = 1;
        res->keep_alive = 0;
        http_reply(out, 401, "text/plain; charset=utf-8", challenge, need, sizeof need - 1, 0);
        return;
    }
    snprintf(res->user, sizeof res->user, "%s", user);

    if (strncmp(rq->target, "/obix", 5) || (rq->target[5] && rq->target[5] != '/')) {
        static const char nf[] = "404 Not Found: the oBIX lobby is /obix/\n";
        http_reply(out, 404, "text/plain; charset=utf-8", NULL, nf, sizeof nf - 1, rq->keep_alive);
        return;
    }
    struct ctx c = { .s = s, .user = res->user, .role = role };
    snprintf(c.base, sizeof c.base, "%s://%s", scheme, rq->host[0] ? rq->host : "localhost");

    xmlDocPtr doc = NULL;
    struct obix_buf body = { 0 };
    pthread_mutex_lock(&s->lock);
    if (rq->content_length && !strcmp(rq->method, "GET")) {
        /* a GET with a body: ignored */
    } else if (rq->content_length && !(doc = parse_body(rq))) {
        write_err(&body, &c, NULL, "", NULL, "request body is not a well-formed oBIX XML document (no DTD)");
    }
    if (!body.len)
        dispatch(&body, &c, rq->method, rq->target, doc ? xmlDocGetRootElement(doc) : NULL, 0);
    pthread_mutex_unlock(&s->lock);
    if (doc)
        xmlFreeDoc(doc);

    if (body.failed) {
        obix_buf_free(&body);
        obix_http_error(500, out);
        res->keep_alive = 0;
        return;
    }
    static const char prolog[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    struct obix_buf all = { 0 };
    buf_put(&all, prolog, sizeof prolog - 1);
    buf_put(&all, body.p, body.len);
    obix_buf_free(&body);
    if (all.failed) {
        obix_buf_free(&all);
        obix_http_error(500, out);
        res->keep_alive = 0;
        return;
    }
    http_reply(out, 200, "text/xml; charset=utf-8", NULL, all.p, all.len, rq->keep_alive);
    obix_buf_free(&all);
}
