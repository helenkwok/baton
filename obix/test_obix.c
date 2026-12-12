/*
 * Host tests of the obix library: the HTTP parser (fixed cases and random mutations) and the server against a fake
 * point source. Run with: make -C obix test   (builds with AddressSanitizer and UBSan)
 * SPDX-License-Identifier: Apache-2.0
 */
#define _POSIX_C_SOURCE 200809L
#include "obix.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libxml/parser.h>

static int failures, checks;

#define CHECK(cond, ...)                                                                                       \
    do {                                                                                                       \
        checks++;                                                                                              \
        if (!(cond)) {                                                                                         \
            failures++;                                                                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                               \
            fprintf(stderr, __VA_ARGS__);                                                                      \
            fputc('\n', stderr);                                                                               \
        }                                                                                                      \
    } while (0)

/* ---------------------------------------------------------------- fake point source */

static struct obix_point pts[4];
static struct obix_value vals[4];
static char last_write[128];
static int64_t fake_ms = 1000000;

static int fake_read(void *ctx, int idx, struct obix_value *v)
{
    (void)ctx;
    *v = vals[idx];
    return 0;
}

static enum obix_werr fake_write(void *ctx, int idx, const char *user, const char *text, char *why, size_t n)
{
    (void)ctx;
    snprintf(last_write, sizeof last_write, "%s %s %s", user, pts[idx].path, text);
    if (!strcmp(text, "999")) {
        snprintf(why, n, "value out of range");
        return OBIX_W_RANGE;
    }
    if (!strcmp(text, "null")) {
        vals[idx].pa_set &= ~(1u << 9);
    } else {
        vals[idx].pa_set |= 1u << 9;
        vals[idx].pa[9] = !strcmp(text, "true") ? 1 : !strcmp(text, "false") ? 0 : strtod(text, NULL);
        vals[idx].value = vals[idx].pa[9];
    }
    vals[idx].seq++;
    return OBIX_W_OK;
}

static enum obix_role fake_login(void *ctx, const char *user, const char *pw)
{
    (void)ctx;
    if (!strcmp(user, "op") && !strcmp(pw, "secret:1"))
        return OBIX_ROLE_WRITE;
    if (!strcmp(user, "viewer") && !strcmp(pw, "secret2"))
        return OBIX_ROLE_READ;
    return OBIX_ROLE_NONE;
}

static int64_t fake_now(void *ctx)
{
    (void)ctx;
    return fake_ms;
}

static void setup(void)
{
    memset(pts, 0, sizeof pts);
    snprintf(pts[0].path, sizeof pts[0].path, "ahu-1/supply-air-temp");
    snprintf(pts[0].display_name, sizeof pts[0].display_name, "Supply <air> & \"temp\"");
    snprintf(pts[0].units, sizeof pts[0].units, "degrees-celsius");
    pts[0].min = 5;
    pts[0].max = 40;
    snprintf(pts[1].path, sizeof pts[1].path, "ahu-1/setpoint");
    snprintf(pts[1].units, sizeof pts[1].units, "percent");
    pts[1].writable = 1;
    pts[1].min = pts[1].max = NAN;
    snprintf(pts[2].path, sizeof pts[2].path, "ahu-1/fan");
    snprintf(pts[2].units, sizeof pts[2].units, "-");
    pts[2].writable = pts[2].is_bool = 1;
    pts[2].min = pts[2].max = NAN;
    snprintf(pts[3].path, sizeof pts[3].path, "tank-1/flag");
    pts[3].is_bool = 1;
    pts[3].min = pts[3].max = NAN;
    memset(vals, 0, sizeof vals);
    vals[0] = (struct obix_value){ .has_value = 1, .value = 18.25, .ts_sec = 1700000000, .seq = 1 };
    vals[1] = (struct obix_value){ .has_value = 1, .value = 50, .seq = 1, .has_pa = 1, .pa_set = 1u << 7 };
    vals[1].pa[7] = 50;
    vals[2] = (struct obix_value){ .has_value = 1, .value = 0, .seq = 1, .has_pa = 1 };
    vals[3] = (struct obix_value){ .has_value = 0, .status = OBIX_ST_DOWN };
}

/* ---------------------------------------------------------------- helpers */

static void b64(const char *in, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = strlen(in), o = 0;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned char)in[i] << 16 | (i + 1 < n ? (unsigned char)in[i + 1] << 8 : 0) |
                     (i + 2 < n ? (unsigned char)in[i + 2] : 0);
        out[o++] = t[v >> 18 & 63];
        out[o++] = t[v >> 12 & 63];
        out[o++] = i + 1 < n ? t[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = '\0';
}

struct resp {
    int status;
    struct obix_result res;
    char *body;     /* after the header block */
    struct obix_buf raw;
};

static struct obix_server *srv;

static struct resp call(const char *method, const char *target, const char *login, const char *body)
{
    char req[OBIX_MAX_BODY + 4096], auth[256] = "";
    if (login) {
        char enc[200];
        b64(login, enc);
        snprintf(auth, sizeof auth, "Authorization: Basic %s\r\n", enc);
    }
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: gw.test:8443\r\n%sContent-Length: %zu\r\n\r\n%s",
                     method, target, auth, body ? strlen(body) : 0, body ? body : "");
    struct resp r;
    memset(&r, 0, sizeof r);
    struct obix_request rq;
    long got = obix_http_parse(req, (size_t)n, &rq);
    if (got != n) {
        r.status = got < 0 ? (int)-got : -1;
        return r;
    }
    obix_server_handle(srv, &rq, "http", &r.raw, &r.res);
    sscanf(r.raw.p, "HTTP/1.1 %d", &r.status);
    char *b = strstr(r.raw.p, "\r\n\r\n");
    r.body = b ? b + 4 : "";
    return r;
}

static int well_formed(const char *s)
{
    xmlDocPtr d = xmlReadMemory(s, (int)strlen(s), "r.xml", NULL, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!d)
        return 0;
    xmlFreeDoc(d);
    return 1;
}

#define OP "op:secret:1"
#define VIEW "viewer:secret2"

/* ---------------------------------------------------------------- parser */

static long parse(const char *s)
{
    struct obix_request rq;
    return obix_http_parse(s, strlen(s), &rq);
}

static void test_parser(void)
{
    const char *ok = "GET /obix/ HTTP/1.1\r\nHost: a\r\n\r\n";
    CHECK(parse(ok) == (long)strlen(ok), "plain GET");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\n") == 0, "incomplete header");
    struct obix_request rq;
    const char *pend = "PUT /obix/x/ HTTP/1.1\r\nHost: a\r\nContent-Length: 10\r\nExpect: 100-continue\r\n\r\nabc";
    CHECK(obix_http_parse(pend, strlen(pend), &rq) == 0 && rq.header_len > 0 && rq.expect_continue,
          "body pending, header complete, expect");
    CHECK(parse("GET /obix/ HTTP/1.1\nHost: a\n\n") == -400, "bare LF");
    CHECK(parse("GET /obix/ HTTP/1.1\r\n\r\n") == -400, "1.1 without Host");
    CHECK(parse("GET /obix/ HTTP/1.0\r\n\r\n") > 0, "1.0 without Host");
    CHECK(parse("POST /obix/ HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n") == -501, "chunked");
    CHECK(parse("POST /obix/ HTTP/1.1\r\nHost: a\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx") == -400,
          "two Content-Length");
    CHECK(parse("POST /obix/ HTTP/1.1\r\nHost: a\r\nContent-Length: +1\r\n\r\nx") == -400, "signed length");
    CHECK(parse("POST /obix/ HTTP/1.1\r\nHost: a\r\nContent-Length: 1 1\r\n\r\nx") == -400, "length with space");
    CHECK(parse("POST /obix/ HTTP/1.1\r\nHost: a\r\nContent-Length: 999999\r\n\r\n") == -413, "body too large");
    CHECK(parse("POST /obix/ HTTP/1.1\r\nHost: a\r\n\r\n") == -411, "POST without length");
    CHECK(parse("DELETE /obix/ HTTP/1.1\r\nHost: a\r\n\r\n") == -405, "DELETE");
    CHECK(parse("get /obix/ HTTP/1.1\r\nHost: a\r\n\r\n") == -400, "lower-case method");
    CHECK(parse("GET /obix/%2e%2e/ HTTP/1.1\r\nHost: a\r\n\r\n") == -400, "percent");
    CHECK(parse("GET /obix/../etc/ HTTP/1.1\r\nHost: a\r\n\r\n") == -400, "dot dot");
    CHECK(parse("GET /obix/./ HTTP/1.1\r\nHost: a\r\n\r\n") == -400, "dot");
    CHECK(parse("GET /obix/?a=1 HTTP/1.1\r\nHost: a\r\n\r\n") == -400, "query");
    CHECK(parse("GET http://a/obix/ HTTP/1.1\r\nHost: a\r\n\r\n") == -400, "absolute form");
    CHECK(parse("GET /obix/ HTTP/2.0\r\nHost: a\r\n\r\n") == -505, "HTTP/2.0");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\n folded\r\n\r\n") == -400, "obsolete folding");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a b\r\n\r\n") == -400, "bad host");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n") == -400, "two hosts");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\nExpect: something\r\n\r\n") == -400, "unknown expect");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\nX: a\x01" "b\r\n\r\n") == -400, "control char in value");
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\nBad Name: 1\r\n\r\n") == -400, "space in field name");
    {
        char big[OBIX_MAX_HEADER + 100];
        int n = snprintf(big, sizeof big, "GET /obix/ HTTP/1.1\r\nHost: a\r\nX: ");
        memset(big + n, 'a', sizeof big - (size_t)n - 1);
        big[sizeof big - 1] = '\0';
        CHECK(parse(big) == -431, "header too large");
        char lt[OBIX_MAX_TARGET + 64];
        n = snprintf(lt, sizeof lt, "GET /");
        memset(lt + n, 'a', OBIX_MAX_TARGET + 1);
        snprintf(lt + n + OBIX_MAX_TARGET + 1, sizeof lt - (size_t)n - OBIX_MAX_TARGET - 1, " HTTP/1.1\r\n\r\n");
        CHECK(parse(lt) == -414, "target too long");
        char many[8192];
        n = snprintf(many, sizeof many, "GET /obix/ HTTP/1.1\r\nHost: a\r\n");
        for (int i = 0; i < 70; i++)
            n += snprintf(many + n, sizeof many - (size_t)n, "X%d: 1\r\n", i);
        snprintf(many + n, sizeof many - (size_t)n, "\r\n");
        CHECK(parse(many) == -431, "too many fields");
    }
    {
        const char nul[] = "GET /obix/ HTTP/1.1\r\nHost: a\0\r\n\r\n";
        struct obix_request r2;
        CHECK(obix_http_parse(nul, sizeof nul - 1, &r2) == -400, "NUL in header");
    }
    CHECK(parse("GET /obix/ HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n") > 0, "connection close");
    {
        const char *s = "GET /obix/ HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n";
        struct obix_request r3;
        obix_http_parse(s, strlen(s), &r3);
        CHECK(!r3.keep_alive, "close honoured");
    }
}

/* Random mutations of valid, logged-in requests. Half mutate the raw bytes (HTTP parser); half mutate only the
 * body and send it with a correct Content-Length, so the XML input and every handler behind it are reached.
 * Nothing may crash, read past a buffer (ASan) or leave a request without a well-formed answer. */
static void fuzz_one(const char *exact, size_t n, unsigned long *answered)
{
    struct obix_request rq;
    long r = obix_http_parse(exact, n, &rq);
    if (r <= 0)
        return;
    CHECK((size_t)r <= n, "length within buffer");
    CHECK(rq.target[0] == '/', "accepted target starts with /");
    struct obix_buf out = { 0 };
    struct obix_result res;
    obix_server_handle(srv, &rq, "http", &out, &res);
    CHECK(out.len > 0 && !strncmp(out.p, "HTTP/1.1 ", 9), "a response for every accepted request");
    if (out.len > 12 && !strncmp(out.p, "HTTP/1.1 200", 12)) {
        char *b = strstr(out.p, "\r\n\r\n");
        CHECK(b && well_formed(b + 4), "a well-formed answer: %s", b ? b + 4 : out.p);
        (*answered)++;
    }
    obix_buf_free(&out);
}

static void test_fuzz(void)
{
    static const char *const heads[][2] = {
        { "GET", "/obix/points/ahu-1/fan/" },
        { "PUT", "/obix/points/ahu-1/setpoint/" },
        { "POST", "/obix/points/ahu-1/fan/writePoint/" },
        { "POST", "/obix/watchService/make/" },
        { "POST", "/obix/batch/" },
        { "PUT", "/obix/points/ahu-1/setpoint/" },
    };
    static const char *const bodies[] = {
        "",
        "<real val=\"5\"/>",
        "<obj is=\"obix:WritePointIn\"><bool name=\"value\" val=\"true\"/></obj>",
        "<obj href=\"obix:WatchService\"/>",
        "<list is=\"obix:BatchIn\"><uri is=\"obix:Read\" val=\"/obix/points/ahu-1/fan/\"/>"
        "<uri is=\"obix:Write\" val=\"/obix/points/ahu-1/setpoint/\"><real name=\"in\" val=\"7\"/></uri>"
        "<uri is=\"obix:Invoke\" val=\"http://gw/obix/points/ahu-1/fan/auto/\"><obj name=\"in\"/></uri></list>",
        "<obj><list name=\"a\"><list><list><real name=\"value\" val=\"1e3\" null=\"false\"/></list></list></list></obj>",
    };
    static const char mut[] = "<>\"'&=/ :;!?[]$\r\n\t0aZ\x80\xff";
    srand(12345);
    unsigned long runs = 0, answered = 0;
    char body[512], req[1024];
    for (int round = 0; round < 300000; round++) {
        int k = round % 6;
        size_t bl = strlen(bodies[k]);
        memcpy(body, bodies[k], bl);
        int raw = round & 1;
        int muts = 1 + rand() % 4;
        if (!raw && bl) {
            for (int m = 0; m < muts && bl; m++) {
                size_t pos = (size_t)rand() % bl;
                switch (rand() % 4) {
                case 0: body[pos] = (char)(rand() % 256); break;
                case 1: body[pos] = mut[rand() % (int)(sizeof mut - 1)]; break;
                case 2: bl = pos; break; /* truncate */
                case 3:
                    if (bl + 8 < sizeof body) {
                        memmove(body + pos + 1, body + pos, bl - pos);
                        body[pos] = mut[rand() % (int)(sizeof mut - 1)];
                        bl++;
                    }
                    break;
                }
            }
        }
        int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: gw:8443\r\nAuthorization: Basic b3A6c2VjcmV0OjE=\r\n"
                                          "Content-Length: %zu\r\n\r\n", heads[k][0], heads[k][1], bl);
        memcpy(req + n, body, bl);
        size_t len = (size_t)n + bl;
        if (raw) {
            for (int m = 0; m < muts; m++) {
                size_t pos = (size_t)rand() % len;
                switch (rand() % 4) {
                case 0: req[pos] = (char)(rand() % 256); break;
                case 1: req[pos] = "\r\n :/0%.\0$"[rand() % 10]; break;
                case 2: len = pos + 1; break;
                case 3:
                    if (len + 1 < sizeof req) {
                        memmove(req + pos + 1, req + pos, len - pos);
                        req[pos] = '9';
                        len++;
                    }
                    break;
                }
            }
        }
        char *exact = malloc(len ? len : 1); /* exact-size copy so ASan sees any read past the end */
        memcpy(exact, req, len);
        fuzz_one(exact, len, &answered);
        free(exact);
        runs++;
    }
    printf("fuzz: %lu mutated requests, %lu answered with an oBIX document\n", runs, answered);
    CHECK(answered > runs / 4, "the fuzz reaches the handlers (%lu of %lu)", answered, runs);
}

/* ---------------------------------------------------------------- server */

static void test_auth(void)
{
    struct resp r = call("GET", "/obix/", NULL, NULL);
    CHECK(r.status == 401 && strstr(r.raw.p, "WWW-Authenticate: Basic") && !r.res.auth_failed, "no login: 401");
    obix_buf_free(&r.raw);
    r = call("GET", "/obix/", "op:wrong", NULL);
    CHECK(r.status == 401 && r.res.auth_failed && !r.res.keep_alive, "wrong password: 401, close");
    obix_buf_free(&r.raw);
    r = call("GET", "/obix/", "Op:secret:1", NULL);
    CHECK(r.status == 401, "user names are lower case");
    obix_buf_free(&r.raw);
    r = call("GET", "/obix/", OP, NULL);
    CHECK(r.status == 200 && !strcmp(r.res.user, "op"), "password with a colon");
    obix_buf_free(&r.raw);
    r = call("GET", "/other/", VIEW, NULL);
    CHECK(r.status == 404, "outside /obix: 404");
    obix_buf_free(&r.raw);
}

static void test_reads(void)
{
    struct resp r = call("GET", "/obix/", VIEW, NULL);
    CHECK(r.status == 200 && strstr(r.raw.p, "Content-Type: text/xml"), "lobby 200 text/xml");
    CHECK(well_formed(r.body), "lobby well-formed");
    CHECK(strstr(r.body, "xmlns=\"" OBIX_NS "\"") && strstr(r.body, "href=\"http://gw.test:8443/obix/\""),
          "lobby namespace and absolute href");
    CHECK(strstr(r.body, "is=\"obix:About\"") && strstr(r.body, "name=\"batch\"") &&
          strstr(r.body, "is=\"obix:WatchService\"") && strstr(r.body, "name=\"tagspaces\"") &&
          strstr(r.body, "name=\"encodings\"") && strstr(r.body, "name=\"bindings\""), "lobby members: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/about/", VIEW, NULL);
    CHECK(well_formed(r.body) && strstr(r.body, "name=\"obixVersion\" val=\"1.1\"") &&
          strstr(r.body, "name=\"serverBootTime\"") && strstr(r.body, "name=\"tz\""), "about: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/ahu-1/supply-air-temp/", VIEW, NULL);
    CHECK(well_formed(r.body), "point well-formed: %s", r.body);
    CHECK(strstr(r.body, "<real ") && strstr(r.body, "val=\"18.25\"") && strstr(r.body, "unit=\"obix:units/celsius\"") &&
          strstr(r.body, "is=\"obix:Point\"") && strstr(r.body, "min=\"5\"") && !strstr(r.body, "status="),
          "read-only real point: %s", r.body);
    CHECK(strstr(r.body, "displayName=\"Supply &lt;air&gt; &amp; &quot;temp&quot;\""), "escaped display name");
    CHECK(strstr(r.body, "name=\"out\"") && strstr(r.body, "name=\"min\"") && strstr(r.body, "name=\"max\"") &&
          strstr(r.body, "name=\"timestamp\" val=\"2023-11-14T22:13:20.000Z\""), "slots and time: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/ahu-1/setpoint", VIEW, NULL); /* no trailing slash */
    CHECK(well_formed(r.body) && strstr(r.body, "obix:WritablePoint") && strstr(r.body, "writable=\"true\"") &&
          strstr(r.body, "name=\"in8\" val=\"50\"") && strstr(r.body, "name=\"in1\" null=\"true\" display=\"{null}\"") &&
          strstr(r.body, "name=\"in16\"") && strstr(r.body, "name=\"fallback\"") &&
          strstr(r.body, "name=\"writePoint\"") && strstr(r.body, "name=\"set\"") && strstr(r.body, "name=\"auto\"") &&
          strstr(r.body, "unit=\"/obix/units/percent/\""), "writable point: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/tank-1/flag/", VIEW, NULL);
    CHECK(well_formed(r.body) && strstr(r.body, "<bool ") && strstr(r.body, "null=\"true\"") &&
          strstr(r.body, "status=\"down\""), "null bool point: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/ahu-1/supply-air-temp/out/", VIEW, NULL);
    CHECK(well_formed(r.body) && strstr(r.body, "name=\"out\"") && strstr(r.body, "val=\"18.25\""), "out: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/", VIEW, NULL);
    CHECK(well_formed(r.body) && strstr(r.body, "href=\"/obix/points/ahu-1/\"") &&
          strstr(r.body, "href=\"/obix/points/tank-1/\""), "point index: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("GET", "/obix/points/ahu-1/", VIEW, NULL);
    CHECK(well_formed(r.body) && strstr(r.body, "href=\"/obix/points/ahu-1/fan/\""), "equipment: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/units/percent/", VIEW, NULL);
    CHECK(well_formed(r.body) && strstr(r.body, "is=\"obix:Unit\"") && strstr(r.body, "name=\"scale\" val=\"0.01\""),
          "unit: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("GET", "/obix/units/cubic-meters-per-hour/", VIEW, NULL);
    CHECK(strstr(r.body, "<int name=\"m\" val=\"3\"/><int name=\"sec\" val=\"-1\"/>"), "unit dimension: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/ahu$2d1/supply$2Dair$2dtemp/", VIEW, NULL); /* Niagara / VOLTTRON escapes */
    CHECK(strstr(r.body, "val=\"18.25\""), "$xx escapes: %s", r.body);
    obix_buf_free(&r.raw);
    const char *bad_escapes[] = { "/obix/points/ahu-1/a$2fb/", "/obix/points/$2e$2e/x/", "/obix/points/ahu-1/x$2/",
                                  "/obix/points/ahu-1/x$zz/", "/obix/points/ahu-1/x$00/", "/obix/points/ahu-1/x$/" };
    for (size_t i = 0; i < sizeof bad_escapes / sizeof bad_escapes[0]; i++) {
        r = call("GET", bad_escapes[i], VIEW, NULL);
        CHECK(strstr(r.body, "obix:BadUriErr") && !strstr(r.body, "<real"), "bad escape %s: %s", bad_escapes[i], r.body);
        obix_buf_free(&r.raw);
    }

    r = call("GET", "/obix/config/ahu-1/supply-air-temp/out/", VIEW, NULL); /* Niagara station layout (obix-js) */
    CHECK(strstr(r.body, "val=\"18.25\"") && strstr(r.body, "displayName=\"Out\""), "config alias, out: %s", r.body);
    obix_buf_free(&r.raw);

    r = call("GET", "/obix/points/ahu-1/nothing/", VIEW, NULL);
    CHECK(r.status == 200 && strstr(r.body, "<err ") && strstr(r.body, "obix:BadUriErr"), "bad uri err: %s", r.body);
    obix_buf_free(&r.raw);
}

static void test_writes(void)
{
    struct resp r = call("PUT", "/obix/points/ahu-1/setpoint/", VIEW, "<real val=\"21.5\"/>");
    CHECK(strstr(r.body, "obix:PermissionErr"), "reader cannot write: %s", r.body);
    obix_buf_free(&r.raw);
    last_write[0] = '\0';
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real val=\"21.5\"/>");
    CHECK(!strcmp(last_write, "op ahu-1/setpoint 21.5") && strstr(r.body, "name=\"in10\" val=\"21.5\""),
          "PUT: %s / %s", last_write, r.body);
    obix_buf_free(&r.raw);
    r = call("POST", "/obix/points/ahu-1/setpoint/writePoint/", OP,
             "<obj is=\"obix:WritePointIn\"><real name=\"value\" val=\"22\"/></obj>");
    CHECK(!strcmp(last_write, "op ahu-1/setpoint 22"), "writePoint: %s", last_write);
    obix_buf_free(&r.raw);
    r = call("POST", "/obix/points/ahu-1/setpoint/set/", OP, "<real val=\"23\"/>"); /* Niagara-style, no namespace */
    CHECK(!strcmp(last_write, "op ahu-1/setpoint 23"), "set: %s", last_write);
    obix_buf_free(&r.raw);
    r = call("POST", "/obix/points/ahu-1/setpoint/auto/", OP, "<real val=\"0\"/>");
    CHECK(!strcmp(last_write, "op ahu-1/setpoint null") && strstr(r.body, "name=\"in10\" null=\"true\""),
          "auto: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real null=\"true\"/>");
    CHECK(!strcmp(last_write, "op ahu-1/setpoint null"), "null write relinquishes");
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/fan/", OP, "<bool xmlns=\"" OBIX_NS "\" val=\"true\"/>");
    CHECK(!strcmp(last_write, "op ahu-1/fan true"), "bool write: %s", last_write);
    obix_buf_free(&r.raw);
    r = call("POST", "/obix/points/ahu-1/fan/", OP, "<bool val=\"false\" />"); /* VOLTTRON's driver */
    CHECK(!strcmp(last_write, "op ahu-1/fan false") && strstr(r.body, "name=\"in10\" val=\"false\""),
          "POST to the point: %s", r.body);
    obix_buf_free(&r.raw);
    last_write[0] = '\0';
    r = call("PUT", "/obix/points/ahu-1/fan/", OP, "<real val=\"1\"/>");
    CHECK(!last_write[0] && strstr(r.body, "<err "), "type mismatch refused: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real val=\"nan\"/>");
    CHECK(!last_write[0] && strstr(r.body, "<err "), "nan refused");
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real val=\"1e999\"/>");
    CHECK(!last_write[0] && strstr(r.body, "<err "), "overflow refused");
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real val=\"999\"/>");
    CHECK(strstr(r.body, "<err ") && !strstr(r.body, " is=\"") && strstr(r.body, "out of range"),
          "range error passed on as a plain err: %s", r.body);
    obix_buf_free(&r.raw);
    last_write[0] = '\0';
    r = call("PUT", "/obix/points/ahu-1/supply-air-temp/", OP, "<real val=\"1\"/>");
    CHECK(!last_write[0] && strstr(r.body, "obix:PermissionErr"), "read-only point");
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP,
             "<!DOCTYPE r [<!ENTITY a \"aaaa\"><!ENTITY b \"&a;&a;&a;&a;\">]><real val=\"&b;\"/>");
    CHECK(!last_write[0] && strstr(r.body, "<err "), "DTD refused: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real val=\"1\">");
    CHECK(!last_write[0] && strstr(r.body, "<err "), "malformed XML refused");
    obix_buf_free(&r.raw);
    r = call("PUT", "/obix/points/ahu-1/setpoint/", OP, "<real xmlns:x=\"urn:x\" x:val=\"5\" val=\"6\"/>");
    CHECK(!strcmp(last_write, "op ahu-1/setpoint 6") || !strcmp(last_write, "op ahu-1/setpoint 5"),
          "namespaced attribute: %s", last_write);
    obix_buf_free(&r.raw);
}

static void test_watches(void)
{
    struct resp r = call("POST", "/obix/watchService/make/", VIEW, "<obj href=\"obix:WatchService\"/>");
    char *h = strstr(r.body, "href=\"http://gw.test:8443/obix/watchService/w");
    CHECK(h && well_formed(r.body) && strstr(r.body, "is=\"obix:Watch\"") && strstr(r.body, "val=\"PT60S\""),
          "make: %s", r.body);
    char id[32] = "";
    if (h)
        sscanf(h + strlen("href=\"http://gw.test:8443/obix/watchService/"), "%31[^/]", id);
    obix_buf_free(&r.raw);
    char path[128];

    snprintf(path, sizeof path, "/obix/watchService/%s/add/", id);
    r = call("POST", path, VIEW,
             "<obj is=\"obix:WatchIn\"><list name=\"hrefs\"><uri val=\"/obix/points/ahu-1/setpoint/\"/>"
             "<uri val=\"http://gw.test:8443/obix/points/ahu-1/supply-air-temp\"/><uri val=\"/obix/nope/\"/></list></obj>");
    CHECK(well_formed(r.body) && strstr(r.body, "is=\"obix:WatchOut\"") &&
          strstr(r.body, "href=\"/obix/points/ahu-1/setpoint/\"") &&
          strstr(r.body, "href=\"http://gw.test:8443/obix/points/ahu-1/supply-air-temp\"") &&
          strstr(r.body, "obix:BadUriErr\" href=\"/obix/nope/\""), "add: %s", r.body);
    obix_buf_free(&r.raw);

    snprintf(path, sizeof path, "/obix/watchService/%s/pollChanges/", id);
    r = call("POST", path, VIEW, NULL);
    CHECK(strstr(r.body, "<list name=\"values\" of=\"obix:obj\"></list>"), "no changes: %s", r.body);
    obix_buf_free(&r.raw);
    vals[0].seq++;
    vals[0].value = 19;
    r = call("POST", path, VIEW, NULL);
    CHECK(strstr(r.body, "val=\"19\"") && !strstr(r.body, "setpoint"), "one change: %s", r.body);
    obix_buf_free(&r.raw);
    vals[0].status = OBIX_ST_DOWN; /* a status change alone is a change */
    r = call("POST", path, VIEW, NULL);
    CHECK(strstr(r.body, "status=\"down\""), "status change: %s", r.body);
    obix_buf_free(&r.raw);
    vals[0].status = OBIX_ST_OK;
    r = call("POST", path, VIEW, NULL);
    obix_buf_free(&r.raw);

    snprintf(path, sizeof path, "/obix/watchService/%s/pollRefresh/", id);
    r = call("POST", path, VIEW, NULL);
    CHECK(strstr(r.body, "setpoint") && strstr(r.body, "supply-air-temp"), "refresh: %s", r.body);
    obix_buf_free(&r.raw);

    snprintf(path, sizeof path, "/obix/watchService/%s/", id);
    r = call("GET", path, OP, NULL);
    CHECK(strstr(r.body, "obix:BadUriErr"), "another user cannot use the watch: %s", r.body);
    obix_buf_free(&r.raw);

    snprintf(path, sizeof path, "/obix/watchService/%s/remove/", id);
    r = call("POST", path, VIEW, "<obj is=\"obix:WatchIn\"><list name=\"hrefs\"><uri val=\"/obix/points/ahu-1/setpoint/\"/></list></obj>");
    CHECK(strstr(r.body, "obix:Nil"), "remove: %s", r.body);
    obix_buf_free(&r.raw);
    snprintf(path, sizeof path, "/obix/watchService/%s/pollRefresh/", id);
    r = call("POST", path, VIEW, NULL);
    CHECK(!strstr(r.body, "setpoint") && strstr(r.body, "supply-air-temp"), "removed: %s", r.body);
    obix_buf_free(&r.raw);

    snprintf(path, sizeof path, "/obix/watchService/%s/lease/", id);
    r = call("PUT", path, VIEW, "<reltime val=\"PT2S\"/>");
    CHECK(strstr(r.body, "val=\"PT2S\""), "lease: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", path, VIEW, "<reltime val=\"P1D\"/>");
    CHECK(strstr(r.body, "val=\"PT3600S\""), "lease capped: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", path, VIEW, "<reltime val=\"PT1M30S\"/>");
    CHECK(strstr(r.body, "val=\"PT90S\""), "lease minutes: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", path, VIEW, "<reltime val=\"5\"/>");
    CHECK(strstr(r.body, "<err "), "bad duration: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", path, VIEW, "<real val=\"5000\"/>"); /* obix-js: milliseconds */
    CHECK(strstr(r.body, "val=\"PT5S\""), "lease in ms: %s", r.body);
    obix_buf_free(&r.raw);
    r = call("PUT", path, VIEW, "<reltime val=\"PT1M30S\"/>");
    obix_buf_free(&r.raw);
    snprintf(path, sizeof path, "/obix/watchService/%s/", id);
    r = call("GET", path, VIEW, NULL);
    CHECK(strstr(r.body, "name=\"add\" href=\"http://gw.test:8443/obix/watchService/") &&
          !strstr(r.body, "bufferDelay"), "absolute op hrefs: %s", r.body);
    obix_buf_free(&r.raw);
    snprintf(path, sizeof path, "/obix/watchService/%s/add/", id);
    r = call("POST", path, VIEW, "<obj><list><uri val=\"/obix/config/ahu-1/fan/\"/></list></obj>");
    CHECK(strstr(r.body, "href=\"/obix/config/ahu-1/fan/\""), "watch with config path: %s", r.body);
    obix_buf_free(&r.raw);
    snprintf(path, sizeof path, "/obix/watchService/%s/lease/", id);
    fake_ms += 91000;
    snprintf(path, sizeof path, "/obix/watchService/%s/pollChanges/", id);
    r = call("POST", path, VIEW, NULL);
    CHECK(strstr(r.body, "obix:BadUriErr"), "expired: %s", r.body);
    obix_buf_free(&r.raw);

    /* the limit on watches */
    int made = 0;
    for (int i = 0; i < 20; i++) {
        r = call("POST", "/obix/watchService/make/", OP, NULL);
        made += strstr(r.body, "obix:Watch") != NULL;
        obix_buf_free(&r.raw);
    }
    CHECK(made == 16, "16 watches at most (%d)", made);
    fake_ms += 61000; /* all expire */
    r = call("POST", "/obix/watchService/make/", OP, NULL);
    CHECK(strstr(r.body, "obix:Watch"), "expired watches free their slots");
    h = strstr(r.body, "/obix/watchService/w");
    if (h)
        sscanf(h + strlen("/obix/watchService/"), "%31[^/]", id);
    obix_buf_free(&r.raw);
    snprintf(path, sizeof path, "/obix/watchService/%s/delete/", id);
    r = call("POST", path, OP, NULL);
    CHECK(strstr(r.body, "obix:Nil"), "delete");
    obix_buf_free(&r.raw);
    snprintf(path, sizeof path, "/obix/watchService/%s/", id);
    r = call("GET", path, OP, NULL);
    CHECK(strstr(r.body, "obix:BadUriErr"), "deleted watch is gone");
    obix_buf_free(&r.raw);

    /* too many items in one add */
    r = call("POST", "/obix/watchService/make/", OP, NULL);
    h = strstr(r.body, "/obix/watchService/w");
    if (h)
        sscanf(h + strlen("/obix/watchService/"), "%31[^/]", id);
    obix_buf_free(&r.raw);
    char *big = malloc(OBIX_MAX_BODY);
    int n = snprintf(big, OBIX_MAX_BODY, "<obj><list name=\"hrefs\">");
    for (int i = 0; i < 70; i++)
        n += snprintf(big + n, OBIX_MAX_BODY - (size_t)n, "<uri val=\"/obix/points/ahu-1/fan/%d\"/>", i);
    snprintf(big + n, OBIX_MAX_BODY - (size_t)n, "</list></obj>");
    snprintf(path, sizeof path, "/obix/watchService/%s/add/", id);
    r = call("POST", path, OP, big);
    CHECK(strstr(r.body, "too many hrefs"), "too many items: %s", r.body);
    obix_buf_free(&r.raw);
    free(big);
}

/* deep nesting: watch add walks nested lists; libxml2 itself stops documents deeper than its limit */
static void test_deep(void)
{
    struct resp r = call("POST", "/obix/watchService/make/", VIEW, NULL);
    char id[32] = "", path[128];
    char *h = strstr(r.body, "/obix/watchService/w");
    if (h)
        sscanf(h + strlen("/obix/watchService/"), "%31[^/]", id);
    obix_buf_free(&r.raw);
    static char b[OBIX_MAX_BODY];
    static const char uri[] = "<uri val=\"/obix/points/ahu-1/fan/\"/>";
    for (int depth = 250; depth <= 5000; depth += 4750) {
        size_t n = 0;
        memcpy(b + n, "<obj>", 5), n += 5;
        for (int i = 0; i < depth; i++)
            memcpy(b + n, "<list>", 6), n += 6;
        memcpy(b + n, uri, sizeof uri - 1), n += sizeof uri - 1;
        for (int i = 0; i < depth; i++)
            memcpy(b + n, "</list>", 7), n += 7;
        memcpy(b + n, "</obj>", 7); /* with the NUL */
        snprintf(path, sizeof path, "/obix/watchService/%s/add/", id);
        r = call("POST", path, VIEW, b);
        CHECK(r.status == 200 && well_formed(r.body), "nesting %d answered: %.200s", depth, r.body);
        obix_buf_free(&r.raw);
    }
}

static void test_batch(void)
{
    last_write[0] = '\0';
    struct resp r = call("POST", "/obix/batch/", OP,
                         "<list is=\"obix:BatchIn\" of=\"obix:uri\">"
                         "<uri is=\"obix:Read\" val=\"/obix/points/ahu-1/supply-air-temp/\"/>"
                         "<uri is=\"obix:Write\" val=\"/obix/points/ahu-1/setpoint/\"><real name=\"in\" val=\"30\"/></uri>"
                         "<uri is=\"obix:Invoke\" val=\"/obix/points/ahu-1/fan/auto/\"><obj name=\"in\" null=\"true\"/></uri>"
                         "<uri is=\"obix:Read\" val=\"/obix/nope/\"/>"
                         "<uri is=\"obix:Invoke\" val=\"/obix/batch/\"><obj name=\"in\"/></uri>"
                         "</list>");
    CHECK(well_formed(r.body) && strstr(r.body, "is=\"obix:BatchOut\"") && strstr(r.body, "val=\"19\"") && /* set by test_watches */
          strstr(r.body, "name=\"in10\" val=\"30\"") && !strcmp(last_write, "op ahu-1/fan null") &&
          strstr(r.body, "obix:BadUriErr") && strstr(r.body, "no batch inside a batch"), "batch: %s / %s", last_write,
          r.body);
    obix_buf_free(&r.raw);
    r = call("POST", "/obix/batch/", VIEW,
             "<list><uri is=\"obix:Write\" val=\"/obix/points/ahu-1/setpoint/\"><real name=\"in\" val=\"31\"/></uri></list>");
    CHECK(strstr(r.body, "obix:PermissionErr"), "batch write needs a writer: %s", r.body);
    obix_buf_free(&r.raw);
}

int main(void)
{
    setup();
    struct obix_callbacks cb = { .read = fake_read, .write = fake_write, .login = fake_login, .now_ms = fake_now };
    struct obix_config cfg = { .server_name = "test", .product_name = "obix-test", .product_version = "1" };
    srv = obix_server_new(&cfg, pts, 4, &cb);
    if (!srv) {
        fprintf(stderr, "cannot make the server\n");
        return 1;
    }
    test_parser();
    test_auth();
    test_reads();
    test_writes();
    test_watches();
    test_batch();
    test_deep();
    test_fuzz();
    obix_server_free(srv);
    xmlCleanupParser();
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
