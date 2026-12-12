/*
 * askcore.h - the gateway's question service without QNX calls: point table, name matching and the
 * ten tools of tools/router/catalog.json. gateway/askd.c fills the live values from /dev/bms; the host
 * test fills them from text lines in the format /dev/bms read() prints.
 *
 * Every answer is made from the gateway's own data and names the points it used; nothing is generated.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ASKCORE_H
#define ASKCORE_H

#include <stddef.h>
#include <stdint.h>

#define ASK_PRIORITIES 16

enum ask_quality { ASK_Q_UNINIT, ASK_Q_OK, ASK_Q_STALE, ASK_Q_COMM, ASK_Q_RANGE, ASK_Q_INVALID };

struct ask_eq {
    char name[48], kind[32], display[96], element[64], gid[24];
    char tokens[256];               /* lower-case words of name, display and kind */
};

struct ask_pt {
    /* ask.conf */
    char path[96], display[96], element[64], gid[24], link[12], roles[160];
    int eq;                         /* index into ask_site.eq */
    /* points.conf */
    char protocol[16], connection[32], locator[96], encoding[16], units[40];
    int device, writable, is_bool, poll_ms, has_min, has_max;
    double scale, min, max;
    char tokens[384];               /* lower-case words of path, display, equipment and units */
    /* live */
    int quality;                    /* enum ask_quality */
    double value, cmd_value;
    int64_t ts_sec;                 /* 0: never updated */
    int cmd_priority;               /* 0: no command */
    uint32_t pa_set;                /* bit i: priority i+1 holds pa[i] */
    double pa[ASK_PRIORITIES];
    char pa_origin[ASK_PRIORITIES][48]; /* who wrote each slot, as the writer named itself to bmsd ("" unknown) */
    int64_t pa_ts[ASK_PRIORITIES];  /* when (seconds since 1970), 0 unknown */
    int64_t pa_exp[ASK_PRIORITIES]; /* when bmsd will relinquish it (timed override), 0 never */
};

struct ask_site {
    struct ask_eq *eq;
    int neq;
    struct ask_pt *pt;
    int npt;
    int64_t now;                    /* seconds since 1970, for ages */
    char prio_label[ASK_PRIORITIES + 1][200];   /* who writes at each priority, from connections.conf */
    struct {                        /* control loops: who writes their one command point, and at which priority */
        int prio;
        char path[96], what[160];
    } loop[16];
    int nloop;
};

/* growing text buffer */
struct sbuf {
    char *b;
    size_t n, cap;
};
void sb_printf(struct sbuf *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json(struct sbuf *s, const char *text);        /* a JSON string literal, quotes included */
void sb_free(struct sbuf *s);

/* load ask.conf and points.conf (both written by tools/pointgen); 0 or -1 with a message */
int ask_load(struct ask_site *s, const char *ask_conf, const char *points_conf, char *err, size_t errlen);
void ask_free(struct ask_site *s);

/* who writes at which priority: the "command-priority" of the MQTT client and Modbus TCP server and the
   "priority" of each control loop in connections.conf, plus plain text writes and OPC UA (uagwd -w 8) and
   oBIX (obixd -w 10) as slm-gateway.xml starts them */
int ask_load_priorities(struct ask_site *s, const char *connections_conf, char *err, size_t errlen);

/* one value from connections.conf ("<name><TAB><key>=<value> ..."); 0 if found */
int ask_conn_get(const char *connections_conf, const char *name, const char *key, char *out, size_t n);

/* set a point's live state from a /dev/bms read() line: "<value> <units> <quality> <time>[ cmd=<v>@<p>]" */
int ask_parse_line(struct ask_pt *p, const char *line);

/* the catalogue's tool names, in catalog.json order */
extern const char *const ask_tools[];
extern const int ask_ntools;

/* answer with one tool. text: the question, or the tool's argument (point, equipment or target; may be
   empty). Appends JSON members (no braces): "answer", "points" and, when the question names no usable
   point or equipment, "clarify":true. Returns 0, or -1 for an unknown tool. */
int ask_answer(const struct ask_site *s, const char *tool, const char *text, struct sbuf *out);

#endif
