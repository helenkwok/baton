/*
 * obix - a small oBIX 1.1 server library (OASIS oBIX Version 1.1 CS01, REST binding over HTTP, XML encoding).
 *
 * The library knows nothing about sockets, TLS or where the points come from: the application parses each
 * request with obix_http_parse(), hands it to obix_server_handle(), and sends back the bytes it gets; the points
 * are read and written through callbacks. So it builds and is tested on any POSIX system (make -C obix test),
 * and the QNX gateway (gateway/obixd.c) adds TLS and /dev/bms.
 *
 * What it serves, under /obix/:
 *   lobby, about, batch (obix:Read, obix:Write, obix:Invoke), watchService (make; watches with lease, add,
 *   remove, pollChanges, pollRefresh, delete), points/<equipment>/<point>/ (obix:Point, and obix:WritablePoint
 *   with writePoint for points that can be commanded; PUT writes too), and units/ (unit objects in the obix:Unit
 *   form for the units the points use, since oBIX 1.1 ships no unit database).
 * Niagara-style clients also work: a point carries "out", the priority array as "in1".."in16" and "fallback",
 * and the ops "set" (write) and "auto" (relinquish).
 * Every request needs a login (HTTP Basic, so only over TLS); a user can read, or read and write.
 * Errors after a successful login are oBIX err objects in a 200 response (REST binding 2.2); only a missing or
 * wrong login (401) and malformed HTTP (4xx/5xx) use HTTP status codes.
 *
 * Thread safety: obix_server_handle() may be called from several threads; it serialises the handling of requests
 * on one mutex, so read and write (and now_ms) are never called concurrently by one server. login is called before
 * that lock is taken, so it may run concurrently and must be thread-safe.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef OBIX_H
#define OBIX_H

#include <stddef.h>
#include <stdint.h>

#define OBIX_NS "http://docs.oasis-open.org/obix/ns/201506"
#define OBIX_MAX_HEADER 8192
#define OBIX_MAX_BODY 65536
#define OBIX_MAX_TARGET 512
#define OBIX_PRIORITIES 16

/* oBIX status (XSD simpleType "status", highest first); OBIX_ST_OK is written as no status attribute */
enum obix_status {
    OBIX_ST_OK = 0, OBIX_ST_OVERRIDDEN, OBIX_ST_UNACKED, OBIX_ST_ALARM, OBIX_ST_UNACKED_ALARM,
    OBIX_ST_DOWN, OBIX_ST_FAULT, OBIX_ST_DISABLED,
};

/* a point as the application describes it */
struct obix_point {
    char path[96];          /* "<equipment>/<point>": letters, digits, '-', '_', '.' */
    char display_name[128];
    char units[48];         /* BACnet engineering-unit name (e.g. "degrees-celsius"); "" or "-" for none */
    int is_bool;
    int writable;           /* can be commanded (has a priority array) */
    double min, max;        /* NaN when there is no limit */
};

/* a point's current state */
struct obix_value {
    int has_value;          /* 0: no value yet (written as null) */
    double value;
    enum obix_status status;
    int64_t ts_sec;         /* time of the value, 0 if none */
    int32_t ts_nsec;
    uint32_t seq;           /* changes whenever the value, its time or the priority array changes */
    int has_pa;             /* writable points: the priority array below is valid */
    uint32_t pa_set;        /* bit i: priority i+1 holds a value */
    double pa[OBIX_PRIORITIES];
};

enum obix_role { OBIX_ROLE_NONE = 0, OBIX_ROLE_READ, OBIX_ROLE_WRITE };
enum obix_werr { OBIX_W_OK = 0, OBIX_W_PERMISSION, OBIX_W_RANGE, OBIX_W_TYPE, OBIX_W_FAILED };

struct obix_callbacks {
    void *ctx;
    /* 0 on success; -1 if the value cannot be read now (the point is then served as null with status down) */
    int (*read)(void *ctx, int idx, struct obix_value *v);
    /* text is the value ("21.5", "true", "false") or "null" to relinquish; why receives a short reason on failure */
    enum obix_werr (*write)(void *ctx, int idx, const char *user, const char *text, char *why, size_t whylen);
    /* the user's role for this password, OBIX_ROLE_NONE if wrong */
    enum obix_role (*login)(void *ctx, const char *user, const char *password);
    /* optional: monotonic milliseconds (default CLOCK_MONOTONIC); used for watch leases */
    int64_t (*now_ms)(void *ctx);
};

struct obix_config {
    const char *server_name;    /* About serverName */
    const char *product_name;   /* About productName */
    const char *product_version;
    const char *product_url;    /* About vendorUrl and productUrl */
    const char *vendor_name;
    const char *tz;             /* About tz, e.g. "UTC" */
    unsigned max_watches;       /* default 16 */
    unsigned max_watch_items;   /* default 64 */
    unsigned lease_default_s;   /* default 60 */
    unsigned lease_max_s;       /* default 3600 */
};

/* ---------- HTTP ---------- */

struct obix_request {
    char method[8];
    char target[OBIX_MAX_TARGET + 1];
    char host[256];             /* Host header ("" if none) */
    char auth[512];             /* the Authorization header's value */
    int keep_alive;             /* the connection may carry another request */
    int expect_continue;        /* "Expect: 100-continue" */
    size_t header_len;          /* > 0 once the header block is complete */
    size_t content_length;
    const char *body;           /* points into the caller's buffer */
};

/* Parses one request at the start of buf. Returns the length of the complete request (header and body), 0 if more
 * bytes are needed (rq->header_len is then > 0 if the header block is already complete), or -<HTTP status> if the
 * request is refused (400, 405, 411, 413, 414, 431, 501, 505). Only CRLF line ends; no Transfer-Encoding; one
 * Content-Length; PUT and POST need one; targets are "/" followed by letters, digits and "-._~/$" only ("$xx" is
 * Niagara's escape of a character in a name, decoded by the server; percent-encoding is refused). */
long obix_http_parse(const char *buf, size_t len, struct obix_request *rq);

struct obix_buf {
    char *p;
    size_t len, cap;
    int failed;                 /* out of memory, or over the 4 MB limit */
};
void obix_buf_free(struct obix_buf *b);

/* a complete HTTP response for a refused request (status from obix_http_parse) */
void obix_http_error(int status, struct obix_buf *out);
/* "HTTP/1.1 100 Continue" */
const char *obix_http_continue(void);

/* ---------- server ---------- */

struct obix_server;
struct obix_server *obix_server_new(const struct obix_config *cfg, const struct obix_point *pts, int npts,
                                    const struct obix_callbacks *cb);
void obix_server_free(struct obix_server *s);

struct obix_result {
    int keep_alive;             /* the connection may stay open */
    int auth_failed;            /* a login was given and refused (the caller may slow down or close) */
    char user[64];              /* the logged-in user, "" if none */
};

/* Answers one complete request (from obix_http_parse) with a complete HTTP response in out (appended).
 * scheme is "https" (or "http" in tests); it and the Host header make the absolute href of each answer. */
void obix_server_handle(struct obix_server *s, const struct obix_request *rq, const char *scheme,
                        struct obix_buf *out, struct obix_result *res);

#endif
