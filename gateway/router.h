/*
 * router.h - the gateway's question router: picks which tool answers an operator's question.
 *
 * Portable C (no QNX calls), so the host test can check it against tools/router/route.py.
 * Model file "QGR1" written by `route.py export`: hashed word 1-2-grams and character 3-5-grams
 * -> embedding bag (mean) -> ReLU layer -> one logit per tool. Details: tools/router/README.md.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ROUTER_H
#define ROUTER_H

#include <stddef.h>

struct router;

/* load a model file; NULL and a message in err on failure */
struct router *router_load(const char *path, char *err, size_t errlen);
void router_free(struct router *r);

int router_ntools(const struct router *r);
const char *router_tool(const struct router *r, int i);
int router_tool_index(const struct router *r, const char *name);   /* -1 if unknown */

/* logits (router_ntools() floats) for a question; only ASCII letters and digits make words, as in
   route.py for ASCII text (other bytes separate words) */
void router_logits(const struct router *r, const char *question, float *z);

/* softmax of the logits into p, and the two best tools (best[1] = -1 when there is one tool) */
void router_rank(const struct router *r, const char *question, float *p, int best[2]);

#endif
