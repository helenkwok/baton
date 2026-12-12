/*
 * askcore.c - the question service's point table, name matching and tools (see askcore.h).
 *
 * Matching (which point, equipment or forecast target a question means) is deterministic: the question's
 * words, minus common question words, are compared with each point's words (path, display name, its
 * equipment's name, display name and kind, units). Words match when equal, or when both have at least 4
 * letters and one starts with the other or they share the first 5 letters ("temp"/"temperature",
 * "chiller"/"chilled"). A word counts more when fewer points have it (log(1 + N/df)). A full path in the
 * question wins. Equal best scores give several points, and each is answered.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "askcore.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *const ask_tools[] = {"read_point", "equipment_status", "command_source", "active_alarms", "forecast",
                                 "setpoint_tracking", "energy_breakdown", "outdoor_conditions", "grid_conditions",
                                 "point_metadata"};
const int ask_ntools = (int)(sizeof ask_tools / sizeof ask_tools[0]);

/* ---- text buffer ---- */

void sb_printf(struct sbuf *s, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return;
    }
    if (s->n + (size_t)need + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 256;
        while (cap < s->n + (size_t)need + 1)
            cap *= 2;
        char *b = realloc(s->b, cap);
        if (!b) {
            va_end(ap2);
            return;
        }
        s->b = b;
        s->cap = cap;
    }
    vsnprintf(s->b + s->n, s->cap - s->n, fmt, ap2);
    va_end(ap2);
    s->n += (size_t)need;
}

void sb_json(struct sbuf *s, const char *t)
{
    sb_printf(s, "\"");
    for (const unsigned char *c = (const unsigned char *)t; *c; c++) {
        if (*c == '"' || *c == '\\')
            sb_printf(s, "\\%c", *c);
        else if (*c == '\n')
            sb_printf(s, "\\n");
        else if (*c == '\t')
            sb_printf(s, "\\t");
        else if (*c < 0x20)
            sb_printf(s, "\\u%04x", *c);
        else
            sb_printf(s, "%c", *c);
    }
    sb_printf(s, "\"");
}

void sb_free(struct sbuf *s)
{
    free(s->b);
    s->b = NULL;
    s->n = s->cap = 0;
}

/* ---- loading ---- */

static const struct {
    const char *units, *shown, *alias;
} UNITS[] = {
    {"degrees-celsius", "°C", "celsius degrees"},
    {"percent", "%", "percent"},
    {"percent-relative-humidity", "% RH", "rh humidity"},
    {"kilowatts", "kW", "kw"},
    {"kilowatt-hours", "kWh", "kwh"},
    {"megawatts", "MW", "mw"},
    {"hertz", "Hz", "hz"},
    {"amperes", "A", "amps"},
    {"volts", "V", "volts"},
    {"minutes", "min", "minutes"},
    {"hours", "h", "hours"},
    {"kilopascals", "kPa", "kpa"},
    {"cubic-meters-per-hour", "m³/h", "m3h"},
    {"cubic-meters", "m³", "m3"},
    {"watts-per-square-meter", "W/m²", "wm2"},
    {"micrograms-per-cubic-meter", "µg/m³", "ugm3"},
};

static const char *unit_shown(const char *u)
{
    for (size_t i = 0; i < sizeof UNITS / sizeof UNITS[0]; i++)
        if (!strcmp(UNITS[i].units, u))
            return UNITS[i].shown;
    return !strcmp(u, "no-units") || !strcmp(u, "-") ? "" : u;
}

/* append the lower-case ASCII words of src to dst, each followed by a space */
static void add_words(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(dst);
    for (const char *c = src; *c;) {
        if (!isalnum((unsigned char)*c)) {
            c++;
            continue;
        }
        while (*c && isalnum((unsigned char)*c) && n + 2 < cap)
            dst[n++] = (char)tolower((unsigned char)*c++);
        while (*c && isalnum((unsigned char)*c))
            c++;
        if (n + 1 < cap)
            dst[n++] = ' ';
        dst[n] = 0;
    }
}

static int split_tabs(char *line, char **f, int max)
{
    int n = 0;
    line[strcspn(line, "\r\n")] = 0;
    while (n < max) {
        f[n++] = line;
        char *t = strchr(line, '\t');
        if (!t)
            break;
        *t = 0;
        line = t + 1;
    }
    return n;
}

#define COPY(dst, src) snprintf((dst), sizeof(dst), "%s", (src))

static int find_eq(const struct ask_site *s, const char *name, size_t len)
{
    for (int i = 0; i < s->neq; i++)
        if (strlen(s->eq[i].name) == len && !strncmp(s->eq[i].name, name, len))
            return i;
    return -1;
}

static int find_pt(const struct ask_site *s, const char *path)
{
    for (int i = 0; i < s->npt; i++)
        if (!strcmp(s->pt[i].path, path))
            return i;
    return -1;
}

int ask_load(struct ask_site *s, const char *ask_conf, const char *points_conf, char *err, size_t errlen)
{
    memset(s, 0, sizeof *s);
    FILE *f = fopen(ask_conf, "r");
    if (!f) {
        snprintf(err, errlen, "%s: cannot open", ask_conf);
        return -1;
    }
    char line[1024], *fl[8];
    int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        int n = split_tabs(line, fl, 8);
        if (!strcmp(fl[0], "equipment") && n == 6) {
            struct ask_eq *e = realloc(s->eq, (size_t)(s->neq + 1) * sizeof *e);
            if (!e)
                break;
            s->eq = e;
            e = &s->eq[s->neq++];
            memset(e, 0, sizeof *e);
            COPY(e->name, fl[1]);
            COPY(e->kind, fl[2]);
            COPY(e->display, fl[3]);
            COPY(e->element, fl[4]);
            COPY(e->gid, fl[5]);
            add_words(e->tokens, sizeof e->tokens, e->name);
            add_words(e->tokens, sizeof e->tokens, e->display);
            add_words(e->tokens, sizeof e->tokens, e->kind);
        } else if (!strcmp(fl[0], "point") && n == 7) {
            const char *slash = strchr(fl[1], '/');
            int eq = slash ? find_eq(s, fl[1], (size_t)(slash - fl[1])) : -1;
            if (eq < 0) {
                snprintf(err, errlen, "%s:%d: point %s has no equipment line before it", ask_conf, ln, fl[1]);
                fclose(f);
                ask_free(s);
                return -1;
            }
            struct ask_pt *p = realloc(s->pt, (size_t)(s->npt + 1) * sizeof *p);
            if (!p)
                break;
            s->pt = p;
            p = &s->pt[s->npt++];
            memset(p, 0, sizeof *p);
            COPY(p->path, fl[1]);
            COPY(p->display, fl[2]);
            COPY(p->element, fl[3]);
            COPY(p->gid, fl[4]);
            COPY(p->link, fl[5]);
            COPY(p->roles, strcmp(fl[6], "-") ? fl[6] : "");
            p->eq = eq;
            COPY(p->units, "-");
        } else {
            snprintf(err, errlen, "%s:%d: not an equipment or point line", ask_conf, ln);
            fclose(f);
            ask_free(s);
            return -1;
        }
    }
    fclose(f);
    if (!s->npt) {
        snprintf(err, errlen, "%s: no points", ask_conf);
        ask_free(s);
        return -1;
    }
    f = fopen(points_conf, "r");
    if (!f) {
        snprintf(err, errlen, "%s: cannot open", points_conf);
        ask_free(s);
        return -1;
    }
    char *pf[14];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        if (split_tabs(line, pf, 14) != 13)
            continue;
        int i = find_pt(s, pf[0]);
        if (i < 0)
            continue;                   /* a point askd does not describe: left out of answers */
        struct ask_pt *p = &s->pt[i];
        p->is_bool = !strcmp(pf[1], "bool");
        COPY(p->protocol, pf[2]);
        COPY(p->connection, pf[3]);
        p->device = atoi(pf[4]);
        COPY(p->locator, pf[5]);
        COPY(p->encoding, pf[6]);
        p->scale = atof(pf[7]);
        p->writable = !strcmp(pf[8], "rw");
        p->has_min = strcmp(pf[9], "-") != 0;
        p->min = atof(pf[9]);
        p->has_max = strcmp(pf[10], "-") != 0;
        p->max = atof(pf[10]);
        p->poll_ms = atoi(pf[11]);
        COPY(p->units, pf[12]);
    }
    fclose(f);
    for (int i = 0; i < s->npt; i++) {
        struct ask_pt *p = &s->pt[i];
        const struct ask_eq *e = &s->eq[p->eq];
        add_words(p->tokens, sizeof p->tokens, p->path);
        add_words(p->tokens, sizeof p->tokens, p->display);
        add_words(p->tokens, sizeof p->tokens, e->display);
        add_words(p->tokens, sizeof p->tokens, e->kind);
        add_words(p->tokens, sizeof p->tokens, p->units);
        for (size_t u = 0; u < sizeof UNITS / sizeof UNITS[0]; u++)
            if (!strcmp(UNITS[u].units, p->units))
                add_words(p->tokens, sizeof p->tokens, UNITS[u].alias);
    }
    return 0;
}

void ask_free(struct ask_site *s)
{
    free(s->eq);
    free(s->pt);
    memset(s, 0, sizeof *s);
}

int ask_parse_line(struct ask_pt *p, const char *line)
{
    char v[64], u[48], q[24], t[40];
    if (sscanf(line, "%63s %47s %23s %39s", v, u, q, t) != 4)
        return -1;
    static const char *const QN[] = {"uninitialized", "ok", "stale", "comm-failure", "out-of-range", "invalid"};
    p->quality = -1;
    for (int i = 0; i < 6; i++)
        if (!strcmp(q, QN[i]))
            p->quality = i;
    if (p->quality < 0)
        return -1;
    p->value = !strcmp(v, "true") ? 1 : !strcmp(v, "false") ? 0 : atof(v);
    p->ts_sec = 0;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (sscanf(t, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
               &tm.tm_sec) == 6) {
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
        long y = tm.tm_year + 1900, m = tm.tm_mon + 1;  /* days from civil (UTC, no timegm needed) */
        y -= m <= 2;
        long era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
        long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + tm.tm_mday - 1;
        long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        p->ts_sec = (int64_t)(era * 146097 + doe - 719468) * 86400 + tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
    }
    p->cmd_priority = 0;
    p->pa_set = 0;
    const char *c = strstr(line, " cmd=");
    if (c) {
        char cv[64];
        int prio;
        if (sscanf(c + 5, "%63[^@]@%d", cv, &prio) == 2 && prio >= 1 && prio <= ASK_PRIORITIES) {
            p->cmd_value = !strcmp(cv, "true") ? 1 : !strcmp(cv, "false") ? 0 : atof(cv);
            p->cmd_priority = prio;
            p->pa_set = 1u << (prio - 1);
            p->pa[prio - 1] = p->cmd_value;
        }
    }
    return 0;
}

static void label_add(struct ask_site *s, int prio, const char *what)
{
    if (prio < 1 || prio > ASK_PRIORITIES)
        return;
    char *l = s->prio_label[prio];
    size_t n = strlen(l);
    snprintf(l + n, sizeof s->prio_label[prio] - n, "%s%s", n ? " or " : "", what);
}

int ask_conn_get(const char *path, const char *name, const char *key, char *out, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[1024];
    size_t ln = strlen(name), lk = strlen(key);
    int rc = -1;
    while (rc && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, name, ln) || line[ln] != '\t')
            continue;
        for (char *kv = line + ln + 1; *kv;) {
            size_t l = strcspn(kv, " ");
            if (l > lk && !strncmp(kv, key, lk) && kv[lk] == '=') {
                snprintf(out, n, "%.*s", (int)(l - lk - 1), kv + lk + 1);
                rc = 0;
                break;
            }
            kv += l + (kv[l] ? 1 : 0);
        }
    }
    fclose(f);
    return rc;
}

int ask_load_priorities(struct ask_site *s, const char *path, char *err, size_t errlen)
{
    memset(s->prio_label, 0, sizeof s->prio_label);
    s->nloop = 0;
    label_add(s, 8, "a manual operator: plain text writes to /dev/bms or OPC UA writes (uagwd -w 8)");
    label_add(s, 10, "oBIX writes (obixd -w 10)");
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(err, errlen, "%s: cannot open", path);
        return -1;
    }
    char line[1024], v[32], what[160];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#')
            continue;
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab = 0;
        const char *name = line;
        if (!ask_conn_get(path, name, "command-priority", v, sizeof v)) {
            if (!strcmp(name, "mqtt"))
                snprintf(what, sizeof what, "MQTT and Home Assistant commands");
            else if (!strcmp(name, "modbus-server"))
                snprintf(what, sizeof what, "Modbus TCP clients of the gateway");
            else
                snprintf(what, sizeof what, "%.40s commands", name);
            label_add(s, atoi(v), what);
        }
        char cmd[96];
        if (s->nloop < (int)(sizeof s->loop / sizeof s->loop[0]) &&
            !ask_conn_get(path, name, "priority", v, sizeof v) && !ask_conn_get(path, name, "command", cmd, sizeof cmd)) {
            /* a loop writes only its own command point, so the label belongs to that point alone */
            s->loop[s->nloop].prio = atoi(v);
            snprintf(s->loop[s->nloop].path, sizeof s->loop[0].path, "%s", cmd);
            char mode[16] = "pi";
            ask_conn_get(path, name, "mode", mode, sizeof mode);
            snprintf(s->loop[s->nloop].what, sizeof s->loop[0].what, "the %.40s %s on the gateway (ctrld)", name,
                     !strcmp(mode, "reset") ? "outdoor-air reset" :
                     !strcmp(mode, "trim-respond") ? "trim-and-respond reset" :
                     !strcmp(mode, "plant-enable") ? "plant enable (Guideline 36)" : "PI controller");
            s->nloop++;
        }
    }
    fclose(f);
    return 0;
}

/* ---- matching ---- */

#define MAXW 40

static const char *const STOP[] = {
    "a", "an", "the", "is", "are", "was", "were", "be", "been", "am", "what", "whats", "why", "who", "how",
    "when", "where", "which", "of", "at", "to", "in", "on", "for", "from", "by", "with", "me", "my", "our",
    "we", "you", "your", "i", "it", "its", "this", "that", "these", "those", "there", "here", "and", "or",
    "but", "not", "no", "do", "does", "did", "has", "have", "had", "show", "tell", "give", "get", "list",
    "now", "right", "currently", "please", "can", "could", "would", "should", "will", "just", "about", "any",
    "all", "some", "much", "many", "very", "so", "than", "then", "as", "if", "up", "out", "also", "need",
    "want", "know", "see", "look", "check", "value", "values", "reading", "readings", "doing", "going",
    "point", "points", "s", "re", "ll", "d", "t", "us", "anything", "something", "thing", "things"};

struct qw {
    char w[MAXW][32];
    int n;
    char low[512];
};

static void question_words(const char *text, struct qw *q)
{
    q->n = 0;
    size_t i = 0;
    for (; text[i] && i + 1 < sizeof q->low; i++)
        q->low[i] = (char)tolower((unsigned char)text[i]);
    q->low[i] = 0;
    for (const char *c = q->low; *c && q->n < MAXW;) {
        if (!isalnum((unsigned char)*c)) {
            c++;
            continue;
        }
        char w[32];
        size_t n = 0;
        while (*c && isalnum((unsigned char)*c)) {
            if (n + 1 < sizeof w)
                w[n++] = *c;
            c++;
        }
        w[n] = 0;
        int skip = 0;
        for (size_t k = 0; k < sizeof STOP / sizeof STOP[0] && !skip; k++)
            skip = !strcmp(w, STOP[k]);
        for (int k = 0; k < q->n && !skip; k++)
            skip = !strcmp(w, q->w[k]);
        if (!skip)
            memcpy(q->w[q->n++], w, n + 1);
    }
}

static int word_match(const char *a, size_t la, const char *b, size_t lb)
{
    if (la == lb && !memcmp(a, b, la))
        return 1;
    size_t m = la < lb ? la : lb, c = 0;
    if (m < 4)
        return 0;
    while (c < m && a[c] == b[c])
        c++;
    return c == m || c >= 5;
}

/* does a token list ("w1 w2 ... ") contain a word matching w? */
static int has(const char *tokens, const char *w)
{
    size_t lw = strlen(w);
    for (const char *t = tokens; *t;) {
        const char *sp = strchr(t, ' ');
        size_t lt = sp ? (size_t)(sp - t) : strlen(t);
        if (lt && word_match(t, lt, w, lw))
            return 1;
        t += lt + (sp ? 1 : 0);
    }
    return 0;
}

typedef int (*pt_filter)(const struct ask_site *, int);

/* scores for every point (0 = not meant); returns the best score */
static double score_points(const struct ask_site *s, const struct qw *q, pt_filter keep, double *score)
{
    double idf[MAXW];
    for (int k = 0; k < q->n; k++) {
        int df = 0;
        for (int i = 0; i < s->npt; i++)
            df += has(s->pt[i].tokens, q->w[k]);
        idf[k] = df ? log(1.0 + (double)s->npt / df) : 0;
    }
    double best = 0;
    for (int i = 0; i < s->npt; i++) {
        score[i] = 0;
        if (keep && !keep(s, i))
            continue;
        const struct ask_pt *p = &s->pt[i];
        for (int k = 0; k < q->n; k++)
            if (has(p->tokens, q->w[k]))
                score[i] += idf[k];
        if (strstr(q->low, p->path))
            score[i] += 100;
        if (score[i] > 0) {                     /* prefer the point with fewest path words left unsaid */
            char pw[128] = "";
            add_words(pw, sizeof pw, p->path);
            char *save = NULL;
            for (char *t = strtok_r(pw, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
                int said = 0;
                for (int k = 0; k < q->n && !said; k++)
                    said = word_match(t, strlen(t), q->w[k], strlen(q->w[k]));
                if (!said)
                    score[i] -= 0.01;
            }
        }
        if (score[i] > best)
            best = score[i];
    }
    return best;
}

/* how strongly the question names equipment e by its own words (name, display name, kind); a word of its
   name counts extra, its full name wins */
static double eq_score(const struct ask_site *s, const struct qw *q, int e)
{
    double sc = 0;
    char nw[64] = "";
    add_words(nw, sizeof nw, s->eq[e].name);
    for (int k = 0; k < q->n; k++) {
        if (!has(s->eq[e].tokens, q->w[k]))
            continue;
        int df = 0;
        for (int j = 0; j < s->neq; j++)
            df += has(s->eq[j].tokens, q->w[k]);
        sc += log(1.0 + (double)s->neq / df) + (has(nw, q->w[k]) ? 0.5 : 0);
    }
    if (strstr(q->low, s->eq[e].name))
        sc += 100;
    return sc;
}

/* the one equipment the question clearly names (a single best score), or -1 */
static int named_equipment(const struct ask_site *s, const struct qw *q)
{
    int best = -1;
    double bs = 0, second = 0;
    for (int e = 0; e < s->neq; e++) {
        double sc = eq_score(s, q, e);
        if (sc > bs) {
            second = bs;
            bs = sc;
            best = e;
        } else if (sc > second) {
            second = sc;
        }
    }
    return bs > 0 && bs - second > 0.01 ? best : -1;
}

/* the best-scoring points (ties within 0.005), at most max; 0 when nothing matches. When the question
   clearly names one piece of equipment and some of its points match, only its points count ("is the tank
   getting low" means tank-1, not the UPS's battery-low). */
static int match_points(const struct ask_site *s, const char *text, pt_filter keep, int *out, int max)
{
    struct qw q;
    question_words(text, &q);
    double *score = calloc((size_t)s->npt, sizeof *score);
    if (!score)
        return 0;
    double best = score_points(s, &q, keep, score);
    int e = named_equipment(s, &q);
    if (e >= 0) {
        double eb = 0;
        for (int i = 0; i < s->npt; i++)
            if (s->pt[i].eq == e && score[i] > eb)
                eb = score[i];
        if (eb > 0) {
            for (int i = 0; i < s->npt; i++)
                if (s->pt[i].eq != e)
                    score[i] = 0;
            best = eb;
        }
    }
    int n = 0;
    for (int i = 0; i < s->npt && n < max; i++)
        if (best > 0 && score[i] > 0 && score[i] >= best - 0.005)
            out[n++] = i;
    free(score);
    return n;
}

/* equipment the question names: its own words first (a word of its name counts extra), else the
   equipment of the best-matching point; -1 if none */
static int match_equipment(const struct ask_site *s, const char *text, int (*keep)(const struct ask_site *, int))
{
    struct qw q;
    question_words(text, &q);
    int best = -1;
    double bs = 0;
    for (int e = 0; e < s->neq; e++) {
        if (keep && !keep(s, e))
            continue;
        double sc = eq_score(s, &q, e);
        if (sc > bs) {
            bs = sc;
            best = e;
        }
    }
    if (best >= 0)
        return best;
    int i;
    if (match_points(s, text, NULL, &i, 1) == 1 && (!keep || keep(s, s->pt[i].eq)))
        return s->pt[i].eq;
    return -1;
}

/* ---- answers ---- */

struct ctx {
    const struct ask_site *s;
    struct sbuf text;
    int *order;
    char *used;
    int nused, clarify;
};

static void use(struct ctx *c, int i)
{
    if (!c->used[i]) {
        c->used[i] = 1;
        c->order[c->nused++] = i;
    }
}

static void num(double v, char *b, size_t n)
{
    if (fabs(v) >= 10000)
        snprintf(b, n, "%.0f", v);
    else
        snprintf(b, n, "%.4g", v);
}

static const char *quality_word(int q)
{
    switch (q) {
    case ASK_Q_OK: return "ok";
    case ASK_Q_STALE: return "stale (no update for three poll intervals)";
    case ASK_Q_COMM: return "communication failure";
    case ASK_Q_RANGE: return "out of range";
    case ASK_Q_INVALID: return "could not be calculated";
    default: return "no value yet";
    }
}

static void value_text(const struct ask_pt *p, double v, char *b, size_t n)
{
    if (p->is_bool) {
        snprintf(b, n, "%s", v != 0 ? "true" : "false");
        return;
    }
    char x[32];
    num(v, x, sizeof x);
    const char *u = unit_shown(p->units);
    snprintf(b, n, "%s%s%s", x, *u && strcmp(u, "%") ? " " : "", u);
}

/* "<value>" or "no value yet" or "<value> (communication failure)" */
static void state_text(const struct ask_pt *p, char *b, size_t n)
{
    if (p->quality == ASK_Q_UNINIT) {
        snprintf(b, n, "no value yet");
        return;
    }
    char v[64];
    value_text(p, p->value, v, sizeof v);
    if (p->quality == ASK_Q_OK)
        snprintf(b, n, "%s", v);
    else
        snprintf(b, n, "%s (%s)", v, quality_word(p->quality));
}

static void say(struct ctx *c, int i)
{
    char st[160];
    state_text(&c->s->pt[i], st, sizeof st);
    sb_printf(&c->text, "%s (%s) is %s", c->s->pt[i].display, c->s->pt[i].path, st);
    use(c, i);
}

static const char *role(const struct ask_pt *p, const char *name, char *buf, size_t n)
{
    size_t ln = strlen(name);
    for (const char *r = p->roles; *r;) {
        const char *comma = strchr(r, ',');
        size_t lr = comma ? (size_t)(comma - r) : strlen(r);
        if (lr > ln && !strncmp(r, name, ln) && r[ln] == '=') {
            snprintf(buf, n, "%.*s", (int)(lr - ln - 1), r + ln + 1);
            return buf;
        }
        r += lr + (comma ? 1 : 0);
    }
    return NULL;
}

static void ago(int64_t now, int64_t t, char *b, size_t n)
{
    int64_t d = now - t;
    if (!t)
        snprintf(b, n, "never");
    else if (d < 120)
        snprintf(b, n, "%lld s ago", (long long)(d < 0 ? 0 : d));
    else if (d < 7200)
        snprintf(b, n, "%lld min ago", (long long)(d / 60));
    else if (d < 172800)
        snprintf(b, n, "%lld h ago", (long long)(d / 3600));
    else
        snprintf(b, n, "%lld days ago", (long long)(d / 86400));
}

static void clarify_points(struct ctx *c, const char *what)
{
    c->clarify = 1;
    sb_printf(&c->text, "Which %s? The question names none I know. Equipment:", what);
    for (int e = 0; e < c->s->neq; e++)
        sb_printf(&c->text, "%s %s", e ? "," : "", c->s->eq[e].name);
    sb_printf(&c->text, ".");
}

static int is_writable(const struct ask_site *s, int i) { return s->pt[i].writable; }

static void t_read_point(struct ctx *c, const char *text)
{
    int m[4], n = match_points(c->s, text, NULL, m, 4);
    if (!n)
        {
            clarify_points(c, "point");
            return;
        }
    for (int k = 0; k < n; k++) {
        sb_printf(&c->text, "%s", k ? " " : "");
        say(c, m[k]);
        sb_printf(&c->text, ".");
    }
}

static void t_equipment_status(struct ctx *c, const char *text)
{
    int e = match_equipment(c->s, text, NULL);
    if (e < 0)
        {
            clarify_points(c, "equipment");
            return;
        }
    sb_printf(&c->text, "%s (%s): ", c->s->eq[e].display, c->s->eq[e].name);
    int first = 1;
    for (int i = 0; i < c->s->npt; i++)
        if (c->s->pt[i].eq == e) {
            char st[160];
            state_text(&c->s->pt[i], st, sizeof st);
            sb_printf(&c->text, "%s%s %s", first ? "" : "; ", c->s->pt[i].display, st);
            use(c, i);
            first = 0;
        }
    sb_printf(&c->text, ".");
}

static void priority_source(const struct ask_site *s, const struct ask_pt *p, int prio, char *b, size_t n)
{
    /* the writer as it named itself to bmsd ("bacnet 192.168.1.20:47809", "modbus-tcp 10.0.0.5", "mqtt",
       "opcua operator", "obix operator", "ctrld"); the configuration's label otherwise */
    const char *o = prio >= 1 && prio <= ASK_PRIORITIES ? p->pa_origin[prio - 1] : "";
    if (!strncmp(o, "bacnet", 6) && (o[6] == ' ' || !o[6])) {
        snprintf(b, n, "a BACnet client%s%s (through the gateway's BACnet server)", o[6] ? " at " : "", o[6] ? o + 7 : "");
        return;
    }
    if (!strncmp(o, "modbus-tcp ", 11)) {
        snprintf(b, n, "a Modbus TCP client at %s", o + 11);
        return;
    }
    if (!strcmp(o, "mqtt")) {
        snprintf(b, n, "an MQTT client (a command topic, e.g. Home Assistant)");
        return;
    }
    if (!strncmp(o, "opcua ", 6)) {
        snprintf(b, n, "OPC UA user %s", o + 6);
        return;
    }
    if (!strncmp(o, "obix ", 5)) {
        snprintf(b, n, "oBIX user %s", o + 5);
        return;
    }
    if (o[0] && strcmp(o, "ctrld")) {
        snprintf(b, n, "a writer that named itself \"%s\"", o);
        return;
    }
    for (int i = 0; i < s->nloop; i++)
        if (s->loop[i].prio == prio && !strcmp(s->loop[i].path, p->path)) {
            snprintf(b, n, "%s", s->loop[i].what);
            return;
        }
    if (prio >= 1 && prio <= ASK_PRIORITIES && s->prio_label[prio][0])
        snprintf(b, n, "%s", s->prio_label[prio]);
    else
        snprintf(b, n, "a BACnet client or a plain text write (value@%d) that chose priority %d", prio, prio);
}

static void t_command_source(struct ctx *c, const char *text)
{
    int m[4], n = match_points(c->s, text, is_writable, m, 4);
    if (!n)
        {
            clarify_points(c, "writable point");
            return;
        }
    for (int k = 0; k < n; k++) {
        const struct ask_pt *p = &c->s->pt[m[k]];
        sb_printf(&c->text, "%s", k ? " " : "");
        say(c, m[k]);
        sb_printf(&c->text, ". ");
        if (!p->pa_set) {
            sb_printf(&c->text, "No priority holds a command, so the gateway leaves the device's own value.");
            continue;
        }
        for (int prio = 1; prio <= ASK_PRIORITIES; prio++) {
            if (!(p->pa_set & (1u << (prio - 1))))
                continue;
            char v[64], who[160];
            value_text(p, p->pa[prio - 1], v, sizeof v);
            priority_source(c->s, p, prio, who, sizeof who);
            char when[48] = "";
            if (p->pa_ts[prio - 1]) {
                char a[32];
                ago(c->s->now, p->pa_ts[prio - 1], a, sizeof a);
                snprintf(when, sizeof when, ", %s", a);
            }
            char ends[96] = "";
            if (p->pa_exp[prio - 1] > c->s->now) {
                long long m = (long long)((p->pa_exp[prio - 1] - c->s->now + 59) / 60);
                if (m >= 120)
                    snprintf(ends, sizeof ends, "; its review is due in %lld h", m / 60);
                else
                    snprintf(ends, sizeof ends, "; its review is due in %lld min", m);
            } else if (p->pa_exp[prio - 1]) {
                long long m = (long long)((c->s->now - p->pa_exp[prio - 1]) / 60);
                if (m >= 120)
                    snprintf(ends, sizeof ends, "; OVERDUE: its review was due %lld h ago", m / 60);
                else
                    snprintf(ends, sizeof ends, "; OVERDUE: its review was due %lld min ago", m);
            }
            sb_printf(&c->text, "Priority %d holds %s%s, written by %s%s%s. ", prio, v,
                      prio == p->cmd_priority ? " and wins" : "", who, when, ends);
        }
        sb_printf(&c->text, "(Each writer names itself to bmsd, which logs every write with the writer's process "
                            "id; where a writer gave no name, who writes at that priority is from the gateway's "
                            "configuration.)");
    }
}

static int alarm_on(const struct ask_pt *p)
{
    char r[32];
    if (p->quality != ASK_Q_OK || !role(p, "alarm-if", r, sizeof r))
        return 0;
    if (!strcmp(r, "true"))
        return p->value != 0;
    if (!strcmp(r, "false"))
        return p->value == 0;
    if (r[0] == '>')
        return p->value > atof(r + 1);
    return 0;
}

static void t_active_alarms(struct ctx *c, const char *text)
{
    (void)text;
    int n = 0;
    for (int i = 0; i < c->s->npt; i++) {
        const struct ask_pt *p = &c->s->pt[i];
        if (alarm_on(p) || (p->quality != ASK_Q_OK && p->quality != ASK_Q_UNINIT)) {
            sb_printf(&c->text, "%s", n++ ? "; " : "");
            say(c, i);
        }
    }
    if (n)
        sb_printf(&c->text, ". %d point%s need%s attention.", n, n == 1 ? "" : "s", n == 1 ? "s" : "");
    else
        sb_printf(&c->text, "No active alarms: every point with a value is healthy and no alarm point is on.");
    int u = 0;
    for (int i = 0; i < c->s->npt; i++)
        if (c->s->pt[i].quality == ASK_Q_UNINIT) {
            sb_printf(&c->text, "%s%s", u++ ? ", " : " No data yet (not an alarm): ", c->s->pt[i].path);
            use(c, i);
        }
    if (u)
        sb_printf(&c->text, ".");
}

/* forecast points: locator "<target>@<h>h" or "mae:<target>@<h>h" */
static int forecast_target(const struct ask_site *s, int i, int *is_err)
{
    const struct ask_pt *p = &s->pt[i];
    if (strcmp(p->protocol, "forecast"))
        return -1;
    const char *l = p->locator;
    *is_err = !strncmp(l, "mae:", 4);
    if (*is_err)
        l += 4;
    char t[96];
    snprintf(t, sizeof t, "%.*s", (int)strcspn(l, "@"), l);
    return find_pt(s, t);
}

static int is_target(const struct ask_site *s, int i)
{
    int e;
    for (int j = 0; j < s->npt; j++)
        if (forecast_target(s, j, &e) == i)
            return 1;
    return 0;
}

static void say_forecasts(struct ctx *c, int t)
{
    say(c, t);
    sb_printf(&c->text, " now.");
    for (int j = 0; j < c->s->npt; j++) {
        int e;
        if (forecast_target(c->s, j, &e) != t)
            continue;
        const struct ask_pt *f = &c->s->pt[j];
        const char *h = strchr(f->locator, '@');
        char st[160], when[32];
        state_text(f, st, sizeof st);
        if (e) {
            sb_printf(&c->text, " Mean error of the %s forecast over the last 24 h: %s.", h ? h + 1 : "?",
                      f->quality == ASK_Q_UNINIT ? "not known yet (it needs a day of forecasts to compare)" : st);
        } else {
            ago(c->s->now, f->ts_sec, when, sizeof when);
            sb_printf(&c->text, " In %s: %s", h ? h + 1 : "?", st);
            if (f->quality != ASK_Q_UNINIT)
                sb_printf(&c->text, " (made %s)", when);
            sb_printf(&c->text, ".");
        }
        use(c, j);
    }
}

static void t_forecast(struct ctx *c, const char *text)
{
    int m[4], n = match_points(c->s, text, is_target, m, 4);
    if (!n)                                     /* no target named: every target */
        for (int i = 0; i < c->s->npt && n < 4; i++)
            if (is_target(c->s, i))
                m[n++] = i;
    for (int k = 0; k < n; k++) {
        sb_printf(&c->text, "%s", k ? " " : "");
        say_forecasts(c, m[k]);
    }
    if (!n)
        sb_printf(&c->text, "The gateway makes no forecasts.");
}


static void t_setpoint_tracking(struct ctx *c, const char *text)
{
    struct qw q;
    question_words(text, &q);
    double *score = calloc((size_t)c->s->npt, sizeof *score);
    if (!score)
        return;
    score_points(c->s, &q, NULL, score);
    double best = 0;
    int pair[8][2], np = 0;
    double ps[8];
    for (int i = 0; i < c->s->npt && np < 8; i++) {
        char r[96];
        if (!role(&c->s->pt[i], "setpoint-for", r, sizeof r))
            continue;
        int mv = find_pt(c->s, r);
        if (mv < 0)
            continue;
        pair[np][0] = mv;
        pair[np][1] = i;
        ps[np] = score[i] > score[mv] ? score[i] : score[mv];
        if (ps[np] > best)
            best = ps[np];
        np++;
    }
    free(score);
    int said = 0;
    for (int k = 0; k < np; k++) {
        if (best > 0 && ps[k] < best - 0.005)
            continue;
        const struct ask_pt *mv = &c->s->pt[pair[k][0]], *sp = &c->s->pt[pair[k][1]];
        sb_printf(&c->text, "%s", said++ ? " " : "");
        say(c, pair[k][0]);
        char st[160];
        state_text(sp, st, sizeof st);
        sb_printf(&c->text, "; its setpoint %s (%s) is %s", sp->display, sp->path, st);
        use(c, pair[k][1]);
        if (mv->quality == ASK_Q_OK && sp->quality == ASK_Q_OK && !strcmp(mv->units, sp->units)) {
            double d = mv->value - sp->value;
            char dv[64];
            value_text(mv, fabs(d), dv, sizeof dv);
            if (sp->value != 0)
                sb_printf(&c->text, ": %s %s the setpoint (%.0f %%).", dv, d >= 0 ? "above" : "below",
                          fabs(d) / fabs(sp->value) * 100);
            else
                sb_printf(&c->text, ": %s %s the setpoint.", dv, d >= 0 ? "above" : "below");
        } else {
            sb_printf(&c->text, ", so they cannot be compared now.");
        }
    }
    if (!said)
        sb_printf(&c->text, "The point file names no setpoints.");
}

static void t_energy_breakdown(struct ctx *c, const char *text)
{
    (void)text;
    char r[32];
    int total = -1;
    for (int i = 0; i < c->s->npt; i++)
        if (role(&c->s->pt[i], "energy", r, sizeof r) && !strcmp(r, "site-total"))
            total = i;
    double metered = 0;
    int ok = total >= 0 && c->s->pt[total].quality == ASK_Q_OK, nsub = 0;
    if (total >= 0) {
        say(c, total);
        sb_printf(&c->text, " (whole site).");
    }
    for (int i = 0; i < c->s->npt; i++) {
        const struct ask_pt *p = &c->s->pt[i];
        if (!role(p, "energy", r, sizeof r) || strcmp(r, "submeter"))
            continue;
        sb_printf(&c->text, " Metered: %s, ", c->s->eq[p->eq].display);
        say(c, i);
        if (ok && p->quality == ASK_Q_OK && !strcmp(p->units, c->s->pt[total].units) && c->s->pt[total].value > 0)
            sb_printf(&c->text, " (%.0f %% of the site)", p->value / c->s->pt[total].value * 100);
        sb_printf(&c->text, ".");
        if (p->quality == ASK_Q_OK && total >= 0 && !strcmp(p->units, c->s->pt[total].units))
            metered += p->value;
        else
            ok = 0;
        nsub++;
    }
    if (ok && nsub) {
        char v[64];
        value_text(&c->s->pt[total], c->s->pt[total].value - metered, v, sizeof v);
        sb_printf(&c->text, " Not metered separately (the rest of the site, e.g. fans, controls and base load): "
                            "%s.", v);
    }
    for (int i = 0; i < c->s->npt; i++) {
        const struct ask_pt *p = &c->s->pt[i];
        if (!role(p, "energy", r, sizeof r))
            continue;
        if (!strcmp(r, "cooling")) {
            sb_printf(&c->text, " Cooling delivered (thermal, not electrical): ");
            say(c, i);
            sb_printf(&c->text, ".");
        } else if (!strcmp(r, "intensity")) {
            sb_printf(&c->text, " ");
            say(c, i);
            sb_printf(&c->text, ".");
        }
    }
    if (total < 0)
        sb_printf(&c->text, "The point file names no site meter.");
}

static void t_kinds(struct ctx *c, const char *const *kinds, const char *none)
{
    int n = 0;
    for (int e = 0; e < c->s->neq; e++) {
        int want = 0;
        for (const char *const *k = kinds; *k && !want; k++)
            want = !strcmp(c->s->eq[e].kind, *k);
        if (!want)
            continue;
        sb_printf(&c->text, "%s%s: ", n ? " " : "", c->s->eq[e].display);
        int first = 1;
        for (int i = 0; i < c->s->npt; i++)
            if (c->s->pt[i].eq == e) {
                char st[160];
                state_text(&c->s->pt[i], st, sizeof st);
                sb_printf(&c->text, "%s%s %s", first ? "" : "; ", c->s->pt[i].display, st);
                use(c, i);
                first = 0;
            }
        sb_printf(&c->text, ".");
        n++;
    }
    if (!n)
        sb_printf(&c->text, "%s", none);
}

static void t_outdoor_conditions(struct ctx *c, const char *text)
{
    (void)text;
    static const char *const k[] = {"weather", "air-quality", NULL};
    t_kinds(c, k, "The gateway reads no outdoor data.");
}

static void t_grid_conditions(struct ctx *c, const char *text)
{
    (void)text;
    static const char *const k[] = {"grid", NULL};
    t_kinds(c, k, "The gateway reads no electricity market data.");
    for (int i = 0; i < c->s->npt; i++)
        if (!strcmp(c->s->eq[c->s->pt[i].eq].kind, "grid") && is_target(c->s, i)) {
            sb_printf(&c->text, " Forecast: ");
            say_forecasts(c, i);
        }
}

static void t_point_metadata(struct ctx *c, const char *text)
{
    int m[4], n = match_points(c->s, text, NULL, m, 4);
    if (!n)
        {
            clarify_points(c, "point");
            return;
        }
    for (int k = 0; k < n; k++) {
        const struct ask_pt *p = &c->s->pt[m[k]];
        const struct ask_eq *e = &c->s->eq[p->eq];
        use(c, m[k]);
        sb_printf(&c->text, "%s%s (%s) of %s: protocol %s", k ? " " : "", p->display, p->path, e->display,
                  p->protocol);
        if (strcmp(p->connection, "-") && *p->connection)
            sb_printf(&c->text, ", connection %s", p->connection);
        if (p->device)
            sb_printf(&c->text, ", device %d", p->device);
        if (strcmp(p->locator, "-"))
            sb_printf(&c->text, ", %s %s", !strcmp(p->protocol, "calculated") ? "formula" : "address", p->locator);
        if (strcmp(p->encoding, "-"))
            sb_printf(&c->text, ", encoding %s", p->encoding);
        if (p->scale != 1.0)
            sb_printf(&c->text, ", scale %g", p->scale);
        sb_printf(&c->text, ", %s", p->is_bool ? "Boolean" : "real");
        if (*unit_shown(p->units))
            sb_printf(&c->text, " in %s", p->units);
        if (p->has_min || p->has_max) {
            char lo[32] = "-", hi[32] = "-";
            if (p->has_min)
                num(p->min, lo, sizeof lo);
            if (p->has_max)
                num(p->max, hi, sizeof hi);
            sb_printf(&c->text, ", limits %s to %s", lo, hi);
        }
        sb_printf(&c->text, ", %s, read every %g s.", p->writable ? "writable (priority array)" : "read-only",
                  p->poll_ms / 1000.0);
        if (strcmp(p->element, "-")) {
            if (!strcmp(p->link, "element"))
                sb_printf(&c->text, " Building model: its own element %s, GlobalId %s.", p->element, p->gid);
            else
                sb_printf(&c->text, " Building model: property set QNXGW_Point_%s on %s, GlobalId %s.", p->path,
                          p->element, p->gid);
        }
        char r[96];
        if (role(p, "setpoint-for", r, sizeof r))
            sb_printf(&c->text, " It is the setpoint for %s.", r);
        if (role(p, "commanded-by", r, sizeof r))
            sb_printf(&c->text, " The %s controller commands it at priority 16.", r);
        if (role(p, "alarm-if", r, sizeof r))
            sb_printf(&c->text, " Alarm when %s.", r[0] == '>' ? r : !strcmp(r, "true") ? "true" : "false");
    }
}

static void point_json(struct sbuf *o, const struct ask_site *s, int i)
{
    const struct ask_pt *p = &s->pt[i];
    sb_printf(o, "{\"path\":");
    sb_json(o, p->path);
    sb_printf(o, ",\"display\":");
    sb_json(o, p->display);
    if (p->quality == ASK_Q_UNINIT)
        sb_printf(o, ",\"value\":null");
    else if (p->is_bool)
        sb_printf(o, ",\"value\":%s", p->value != 0 ? "true" : "false");
    else
        sb_printf(o, ",\"value\":%.10g", p->value);
    sb_printf(o, ",\"units\":");
    sb_json(o, p->units);
    static const char *const QN[] = {"uninitialized", "ok", "stale", "comm-failure", "out-of-range", "invalid"};
    sb_printf(o, ",\"quality\":\"%s\"", p->quality >= 0 && p->quality <= 5 ? QN[p->quality] : "?");
    if (p->ts_sec) {
        time_t t = (time_t)p->ts_sec;
        struct tm tm;
        char ts[32];
        gmtime_r(&t, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
        sb_printf(o, ",\"time\":\"%s\"", ts);
    }
    if (p->cmd_priority) {
        if (p->is_bool)
            sb_printf(o, ",\"command\":{\"value\":%s", p->cmd_value != 0 ? "true" : "false");
        else
            sb_printf(o, ",\"command\":{\"value\":%.10g", p->cmd_value);
        sb_printf(o, ",\"priority\":%d}", p->cmd_priority);
    }
    if (p->pa_set) {
        /* every slot that holds a command: who wrote it and when, for operator screens */
        sb_printf(o, ",\"slots\":[");
        int first = 1;
        for (int prio = 1; prio <= ASK_PRIORITIES; prio++) {
            if (!(p->pa_set & (1u << (prio - 1))))
                continue;
            char who[160];
            priority_source(s, p, prio, who, sizeof who);
            sb_printf(o, "%s{\"priority\":%d,\"value\":", first ? "" : ",", prio);
            if (p->is_bool)
                sb_printf(o, "%s", p->pa[prio - 1] != 0 ? "true" : "false");
            else
                sb_printf(o, "%.10g", p->pa[prio - 1]);
            sb_printf(o, ",\"origin\":");
            sb_json(o, p->pa_origin[prio - 1]);
            sb_printf(o, ",\"writer\":");
            sb_json(o, who);
            if (p->pa_ts[prio - 1]) {
                time_t t = (time_t)p->pa_ts[prio - 1];
                struct tm tm;
                char ts[32];
                gmtime_r(&t, &tm);
                strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
                sb_printf(o, ",\"since\":\"%s\"", ts);
            }
            if (p->pa_exp[prio - 1]) {
                time_t t = (time_t)p->pa_exp[prio - 1];
                struct tm tm;
                char ts[32];
                gmtime_r(&t, &tm);
                strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
                sb_printf(o, ",\"expires\":\"%s\"%s", ts, p->pa_exp[prio - 1] <= s->now ? ",\"overdue\":true" : "");
            }
            sb_printf(o, "}");
            first = 0;
        }
        sb_printf(o, "]");
    }
    sb_printf(o, ",\"element\":");
    sb_json(o, p->element);
    sb_printf(o, ",\"globalId\":");
    sb_json(o, p->gid);
    sb_printf(o, "}");
}

int ask_answer(const struct ask_site *s, const char *tool, const char *text, struct sbuf *out)
{
    static void (*const fn[])(struct ctx *, const char *) = {
        t_read_point, t_equipment_status, t_command_source, t_active_alarms, t_forecast,
        t_setpoint_tracking, t_energy_breakdown, t_outdoor_conditions, t_grid_conditions, t_point_metadata};
    int t = -1;
    for (int k = 0; k < ask_ntools; k++)
        if (!strcmp(ask_tools[k], tool))
            t = k;
    if (t < 0)
        return -1;
    struct ctx c = {.s = s};
    c.order = calloc((size_t)s->npt, sizeof *c.order);
    c.used = calloc((size_t)s->npt, 1);
    if (!c.order || !c.used) {
        free(c.order);
        free(c.used);
        return -1;
    }
    fn[t](&c, text ? text : "");
    sb_printf(out, "\"answer\":");
    sb_json(out, c.text.b ? c.text.b : "");
    sb_printf(out, ",\"points\":[");
    for (int k = 0; k < c.nused; k++) {
        if (k)
            sb_printf(out, ",");
        point_json(out, s, c.order[k]);
    }
    sb_printf(out, "]");
    if (c.clarify)
        sb_printf(out, ",\"clarify\":true");
    sb_free(&c.text);
    free(c.order);
    free(c.used);
    return 0;
}
