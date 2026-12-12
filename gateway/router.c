/*
 * router.c - inference of the gateway's question router (see router.h).
 *
 * Features, in the order route.py makes them (the order does not change the mean, but duplicates count):
 *   "w:<word>" for each word, "b:<word> <next>" for each pair, "c:<n-gram>" for the character 3-, 4- and
 *   5-grams of "<word>"; each hashed with 32-bit FNV-1a modulo the bucket count. No words: bucket 0.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "router.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct router {
    uint32_t buckets, dim, hidden, ntools;
    float *E, *W1, *b1, *W2, *b2;   /* E: buckets x dim, W1: dim x hidden, W2: hidden x ntools (row-major) */
    char **names;
    void *blob;
};

#define FNV_OFFSET 0x811C9DC5u
#define FNV_PRIME 0x01000193u

static uint32_t fnv(uint32_t h, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * FNV_PRIME;
    return h;
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

struct router *router_load(const char *path, char *err, size_t errlen)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errlen, "%s: cannot open", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = size > 24 ? malloc((size_t)size + 1) : NULL;
    if (!b || fread(b, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        free(b);
        snprintf(err, errlen, "%s: cannot read", path);
        return NULL;
    }
    fclose(f);
    b[size] = 0;
    struct router *r = calloc(1, sizeof *r);
    uint32_t one = 1;
    if (!r || memcmp(b, "QGR1", 4) != 0 || *(unsigned char *)&one != 1) {   /* the floats are little-endian */
        snprintf(err, errlen, "%s: not a QGR1 model (or big-endian host)", path);
        goto fail;
    }
    r->blob = b;
    r->buckets = rd32(b + 4);
    r->dim = rd32(b + 8);
    r->hidden = rd32(b + 12);
    r->ntools = rd32(b + 16);
    if (!r->buckets || !r->dim || !r->hidden || !r->ntools || r->buckets > (1u << 24) || r->dim > 1024 ||
        r->hidden > 1024 || r->ntools > 256) {
        snprintf(err, errlen, "%s: implausible sizes", path);
        goto fail;
    }
    size_t nf = (size_t)r->buckets * r->dim + (size_t)r->dim * r->hidden + r->hidden +
                (size_t)r->hidden * r->ntools + r->ntools;
    if ((size_t)size < 24 + nf * 4) {
        snprintf(err, errlen, "%s: truncated", path);
        goto fail;
    }
    float *w = (float *)(void *)(b + 24);           /* 24 is a multiple of 4; malloc aligns the blob */
    r->E = w;
    r->W1 = r->E + (size_t)r->buckets * r->dim;
    r->b1 = r->W1 + (size_t)r->dim * r->hidden;
    r->W2 = r->b1 + r->hidden;
    r->b2 = r->W2 + (size_t)r->hidden * r->ntools;
    char *names = (char *)(b + 24 + nf * 4);
    r->names = calloc(r->ntools, sizeof *r->names);
    if (!r->names)
        goto fail;
    for (uint32_t i = 0; i < r->ntools; i++) {
        char *nl = strchr(names, '\n');
        if (!nl || nl == names) {
            snprintf(err, errlen, "%s: tool names missing", path);
            goto fail;
        }
        *nl = 0;
        r->names[i] = names;
        names = nl + 1;
    }
    return r;
fail:
    if (r) {
        free(r->names);
        free(r);
    }
    free(b);
    return NULL;
}

void router_free(struct router *r)
{
    if (r) {
        free(r->names);
        free(r->blob);
        free(r);
    }
}

int router_ntools(const struct router *r) { return (int)r->ntools; }
const char *router_tool(const struct router *r, int i) { return i >= 0 && i < (int)r->ntools ? r->names[i] : NULL; }

int router_tool_index(const struct router *r, const char *name)
{
    for (uint32_t i = 0; i < r->ntools; i++)
        if (!strcmp(r->names[i], name))
            return (int)i;
    return -1;
}

/* the embedding sum is kept in double; numpy averages float32, so logits agree to about 1e-5 */
struct bag {
    const struct router *r;
    double *sum;
    long n;
};

static void add(struct bag *g, uint32_t h)
{
    const float *row = g->r->E + (size_t)(h % g->r->buckets) * g->r->dim;
    for (uint32_t d = 0; d < g->r->dim; d++)
        g->sum[d] += row[d];
    g->n++;
}

static int is_word(char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

void router_logits(const struct router *r, const char *question, float *z)
{
    size_t len = strlen(question);
    char *q = malloc(len + 1);
    double *sum = calloc(r->dim, sizeof *sum);
    float *a = malloc(r->hidden * sizeof *a);
    if (!q || !sum || !a) {
        for (uint32_t t = 0; t < r->ntools; t++)
            z[t] = 0;
        free(q), free(sum), free(a);
        return;
    }
    for (size_t i = 0; i <= len; i++)
        q[i] = (question[i] >= 'A' && question[i] <= 'Z') ? (char)(question[i] - 'A' + 'a') : question[i];
    struct bag g = {r, sum, 0};
    const char *prev = NULL;
    size_t prev_n = 0;
    for (size_t i = 0; i < len;) {                          /* words and bigrams */
        if (!is_word(q[i])) {
            i++;
            continue;
        }
        size_t s = i;
        while (i < len && is_word(q[i]))
            i++;
        add(&g, fnv(fnv(FNV_OFFSET, "w:", 2), q + s, i - s));
        if (prev) {
            uint32_t h = fnv(fnv(FNV_OFFSET, "b:", 2), prev, prev_n);
            add(&g, fnv(fnv(h, " ", 1), q + s, i - s));
        }
        prev = q + s;
        prev_n = i - s;
    }
    for (size_t i = 0; i < len;) {                          /* character n-grams of "<word>" */
        if (!is_word(q[i])) {
            i++;
            continue;
        }
        size_t s = i;
        while (i < len && is_word(q[i]))
            i++;
        size_t wl = i - s + 2;                              /* with '<' and '>' */
        for (size_t n = 3; n <= 5; n++)
            for (size_t k = 0; k + n <= wl; k++) {
                uint32_t h = fnv(FNV_OFFSET, "c:", 2);
                for (size_t j = k; j < k + n; j++) {
                    char c = j == 0 ? '<' : j == wl - 1 ? '>' : q[s + j - 1];
                    h = fnv(h, &c, 1);
                }
                add(&g, h);
            }
    }
    if (g.n == 0)
        add(&g, 0);                                         /* route.py: "or [0]" */
    for (uint32_t h = 0; h < r->hidden; h++)
        a[h] = r->b1[h];
    for (uint32_t d = 0; d < r->dim; d++) {
        float x = (float)(sum[d] / (double)g.n);
        const float *w = r->W1 + (size_t)d * r->hidden;
        for (uint32_t h = 0; h < r->hidden; h++)
            a[h] += x * w[h];
    }
    for (uint32_t t = 0; t < r->ntools; t++)
        z[t] = r->b2[t];
    for (uint32_t h = 0; h < r->hidden; h++) {
        if (a[h] <= 0)
            continue;
        const float *w = r->W2 + (size_t)h * r->ntools;
        for (uint32_t t = 0; t < r->ntools; t++)
            z[t] += a[h] * w[t];
    }
    free(q), free(sum), free(a);
}

void router_rank(const struct router *r, const char *question, float *p, int best[2])
{
    router_logits(r, question, p);
    best[0] = best[1] = -1;
    float m = p[0];
    for (uint32_t t = 1; t < r->ntools; t++)
        if (p[t] > m)
            m = p[t];
    double s = 0;
    for (uint32_t t = 0; t < r->ntools; t++)
        s += exp((double)(p[t] - m));
    for (uint32_t t = 0; t < r->ntools; t++) {
        p[t] = (float)(exp((double)(p[t] - m)) / s);
        if (best[0] < 0 || p[t] > p[best[0]]) {
            best[1] = best[0];
            best[0] = (int)t;
        } else if (best[1] < 0 || p[t] > p[best[1]]) {
            best[1] = (int)t;
        }
    }
}
