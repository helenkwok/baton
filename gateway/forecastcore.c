/*
 * forecastcore - hourly history, waiting forecasts, errors and their state file (see forecastcore.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "forecastcore.h"

#include <math.h>
#include <string.h>

static void add_error(struct target *t, long hour, int horizon, double e)
{
    t->err[t->err_next] = e;
    t->err_h[t->err_next] = horizon;
    t->err_hour[t->err_next] = hour;
    t->err_next = (t->err_next + 1) % MAX_ERRORS;
    if (t->err_n < MAX_ERRORS)
        t->err_n++;
}

void fc_add_sample(struct target *t, long hour, double v)
{
    t->h_hour[t->h_next] = hour;
    t->h_val[t->h_next] = v;
    t->h_next = (t->h_next + 1) % HIST_HOURS;
    if (t->h_n < HIST_HOURS)
        t->h_n++;
    /* forecasts that were for this hour: record their error */
    for (int i = 0; i < t->f_n;) {
        if (t->f_hour[i] == hour)
            add_error(t, hour, t->f_h[i], fabs(t->f_val[i] - v));
        if (t->f_hour[i] <= hour) {
            t->f_n--;
            t->f_hour[i] = t->f_hour[t->f_n];
            t->f_val[i] = t->f_val[t->f_n];
            t->f_h[i] = t->f_h[t->f_n];
        } else {
            i++;
        }
    }
}

int fc_remember(struct target *t, long hour, int horizon, double v)
{
    for (int k = 0; k < t->f_n; k++)
        if (t->f_hour[k] == hour && t->f_h[k] == horizon)
            return 0;
    if (t->f_n >= MAX_PENDING)
        return 0;
    t->f_hour[t->f_n] = hour;
    t->f_val[t->f_n] = v;
    t->f_h[t->f_n] = horizon;
    t->f_n++;
    return 1;
}

int fc_mae(const struct target *t, int horizon, long now_hour, double *out)
{
    double sum = 0;
    int n = 0;
    for (int k = 0; k < t->err_n; k++)
        if (t->err_h[k] == horizon && t->err_hour[k] >= now_hour - MAE_WINDOW) {
            sum += t->err[k];
            n++;
        }
    if (n)
        *out = sum / n;
    return n;
}

void fc_save(FILE *f, const struct target *tg, int ntg)
{
    for (int i = 0; i < ntg; i++) {
        const struct target *t = &tg[i];
        for (int k = 0; k < t->h_n; k++) {
            int j = (t->h_next - t->h_n + k + HIST_HOURS) % HIST_HOURS;
            fprintf(f, "%s\t%ld\t%.6g\n", t->path, t->h_hour[j], t->h_val[j]);
        }
    }
    for (int i = 0; i < ntg; i++) {
        const struct target *t = &tg[i];
        for (int k = 0; k < t->f_n; k++)
            fprintf(f, "F\t%s\t%ld\t%d\t%.6g\n", t->path, t->f_hour[k], t->f_h[k], t->f_val[k]);
        for (int k = 0; k < t->err_n; k++) {
            int j = (t->err_next - t->err_n + k + MAX_ERRORS) % MAX_ERRORS;
            fprintf(f, "E\t%s\t%ld\t%d\t%.6g\n", t->path, t->err_hour[j], t->err_h[j], t->err[j]);
        }
    }
}

static struct target *find(struct target *tg, int ntg, const char *path)
{
    for (int i = 0; i < ntg; i++)
        if (!strcmp(tg[i].path, path))
            return &tg[i];
    return NULL;
}

int fc_load(FILE *f, struct target *tg, int ntg)
{
    char line[256], path[64], kind;
    long hour;
    int horizon;
    double v;
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        struct target *t;
        if ((line[0] == 'F' || line[0] == 'E') && line[1] == '\t') {
            /* written after the history, so the hours they refer to are already known */
            if (sscanf(line, "%c\t%63[^\t]\t%ld\t%d\t%lf", &kind, path, &hour, &horizon, &v) != 5 ||
                !(t = find(tg, ntg, path)))
                continue;
            if (kind == 'E')
                add_error(t, hour, horizon, v);
            else if (!fc_remember(t, hour, horizon, v))
                continue;
            n++;
        } else if (sscanf(line, "%63[^\t]\t%ld\t%lf", path, &hour, &v) == 3 && (t = find(tg, ntg, path))) {
            fc_add_sample(t, hour, v);
            n++;
        }
    }
    return n;
}
