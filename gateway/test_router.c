/*
 * test_router - checks router.c against route.py: test_router MODEL.qgr PARITY.tsv
 * PARITY.tsv comes from `route.py parity` (question, expected best tool, expected logits).
 * The best tool must be the same and every logit within 1e-3.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "router.h"

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: test_router MODEL.qgr PARITY.tsv\n");
        return 2;
    }
    char err[200];
    struct router *r = router_load(argv[1], err, sizeof err);
    if (!r) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    FILE *f = fopen(argv[2], "r");
    if (!f) {
        perror(argv[2]);
        return 1;
    }
    int n = router_ntools(r), rows = 0, bad = 0;
    float *z = malloc(n * sizeof *z);
    double worst = 0;
    static char line[8192];
    while (fgets(line, sizeof line, f)) {
        char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (!t2)
            continue;
        *t1 = 0;
        int want = atoi(t1 + 1);
        router_logits(r, line, z);
        int got = 0;
        char *s = t2 + 1;
        double diff = 0;
        for (int t = 0; t < n; t++) {
            double ref = strtod(s, &s);
            if (fabs(ref - z[t]) > diff)
                diff = fabs(ref - z[t]);
            if (z[t] > z[got])
                got = t;
        }
        if (diff > worst)
            worst = diff;
        if (got != want || diff > 1e-3) {
            bad++;
            fprintf(stderr, "MISMATCH best %d/%d diff %.2g: %.60s\n", got, want, diff, line);
        }
        rows++;
    }
    fclose(f);
    printf("%d questions, %d mismatches, largest logit difference %.2g\n", rows, bad, worst);
    router_free(r);
    free(z);
    return bad || rows == 0;
}
