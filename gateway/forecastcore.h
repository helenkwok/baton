/*
 * forecastcore - the bookkeeping of forecastd that needs neither QNX nor the network: each target's hourly
 * history, the forecasts waiting for their hour, the errors of those that came due, and the state file that
 * keeps all three across restarts. Built into forecastd and into the host test test_forecastcore.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef FORECASTCORE_H
#define FORECASTCORE_H

#include <stdio.h>

#define HIST_HOURS (14 * 24)
#define NFEAT 8
#define MAE_WINDOW 24
#define MAX_PENDING 64
#define MAX_ERRORS (MAE_WINDOW * 4)

struct target {
    char path[64];
    int fd;
    double sum;                 /* readings of the current hour */
    int count;
    long hour;                  /* the current hour (hours since 1970, UTC) */
    long h_hour[HIST_HOURS];    /* hourly means: ring buffer */
    double h_val[HIST_HOURS];
    int h_n, h_next;
    double coef[NFEAT];
    int fitted;
    /* issued forecasts awaiting their hour, and the errors of those that came due */
    long f_hour[MAX_PENDING];
    double f_val[MAX_PENDING];
    int f_h[MAX_PENDING];
    int f_n;
    double err[MAX_ERRORS];
    int err_h[MAX_ERRORS];
    long err_hour[MAX_ERRORS];
    int err_n, err_next;
};

/* Add the mean of a finished hour; forecasts that were for that hour turn into errors. */
void fc_add_sample(struct target *t, long hour, double v);

/* Remember a forecast of <horizon> hours for <hour>, once per hour and horizon. Returns 1 if it was new. */
int fc_remember(struct target *t, long hour, int horizon, double v);

/* Mean absolute error of the <horizon>-hour forecasts whose hour is one of the MAE_WINDOW complete hours
   before now_hour (the hour in progress has no error yet). Returns the number of errors used (0: nothing
   to publish). */
int fc_mae(const struct target *t, int horizon, long now_hour, double *out);

/* State file: one line per hourly mean ("<path>\t<hour>\t<value>", the format of earlier versions),
   then "F\t<path>\t<hour>\t<horizon>\t<value>" per waiting forecast and "E\t<path>\t<hour>\t<horizon>\t<error>"
   per recorded error, oldest first. fc_load returns the number of lines used. */
void fc_save(FILE *f, const struct target *tg, int ntg);
int fc_load(FILE *f, struct target *tg, int ntg);

#endif
