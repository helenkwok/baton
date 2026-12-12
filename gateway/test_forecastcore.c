/*
 * test_forecastcore - host test of forecastd's bookkeeping: errors of forecasts that came due, the error
 * window, and the state file across a restart (with the format of earlier versions still readable).
 *
 * usage: test_forecastcore
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "forecastcore.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

static void check_near(double got, double want, const char *what)
{
    char buf[200];
    snprintf(buf, sizeof buf, "%s (got %g, want %g)", what, got, want);
    check(fabs(got - want) < 1e-9, buf);
}

static struct target *fresh(int n)
{
    struct target *tg = calloc((size_t)n, sizeof *tg);
    if (!tg)
        exit(2);
    snprintf(tg[0].path, sizeof tg[0].path, "grid/sa1-demand");
    if (n > 1)
        snprintf(tg[1].path, sizeof tg[1].path, "ahu-1/return-air-temp");
    return tg;
}

/* save tg, then load it into fresh targets, as a restart does */
static struct target *restart(const struct target *tg, int n, int *lines)
{
    FILE *f = tmpfile();
    if (!f)
        exit(2);
    fc_save(f, tg, n);
    rewind(f);
    struct target *t2 = fresh(n);
    *lines = fc_load(f, t2, n);
    fclose(f);
    return t2;
}

int main(void)
{
    const long h0 = 498500;
    double mae;

    /* errors: a forecast becomes an error when its hour closes; once per hour and horizon */
    struct target *tg = fresh(2);
    struct target *t = &tg[0];
    check(fc_remember(t, h0 + 1, 1, 100) == 1, "new forecast is remembered");
    check(fc_remember(t, h0 + 1, 1, 999) == 0, "second forecast for the same hour and horizon is ignored");
    check(fc_remember(t, h0 + 3, 3, 130) == 1, "forecast of another horizon is remembered");
    check(fc_remember(t, h0 + 2, 1, 110) == 1, "forecast of another hour is remembered");
    fc_add_sample(t, h0, 90);
    check(t->err_n == 0 && t->f_n == 3, "an hour without forecasts records no error");
    fc_add_sample(t, h0 + 1, 120);
    check(t->err_n == 1 && t->f_n == 2, "the forecast for the closed hour turns into one error");
    check(fc_mae(t, 1, h0 + 2, &mae) == 1, "1 h error available");
    check_near(mae, 20, "1 h error is |100 - 120|");
    check(fc_mae(t, 3, h0 + 2, &mae) == 0, "no 3 h error yet");

    /* restart with a forecast still waiting: it must survive and be scored after the restart */
    int lines;
    struct target *tg2 = restart(tg, 2, &lines);
    struct target *u = &tg2[0];
    check(lines == 2 + 2 + 1, "state file: 2 hourly means, 2 waiting forecasts, 1 error");
    check(u->h_n == 2 && u->f_n == 2 && u->err_n == 1, "everything is back after the restart");
    check(fc_mae(u, 1, h0 + 2, &mae) == 1, "error window survives the restart");
    check_near(mae, 20, "same 1 h error after the restart");
    fc_add_sample(u, h0 + 2, 100);
    check(fc_mae(u, 1, h0 + 3, &mae) == 2, "forecast made before the restart is scored after it");
    check_near(mae, 15, "1 h error is the mean of 20 and 10");
    fc_add_sample(u, h0 + 3, 160);
    check(fc_mae(u, 3, h0 + 4, &mae) == 1, "3 h forecast made before the restart is scored");
    check_near(mae, 30, "3 h error is |130 - 160|");
    check(u->f_n == 0, "no forecast left waiting");

    /* the window: errors older than MAE_WINDOW hours drop out */
    check(fc_mae(u, 1, h0 + 2 + MAE_WINDOW, &mae) == 1, "only the newer 1 h error is inside the window");
    check_near(mae, 10, "window keeps the error of hour h0+2");
    check(fc_mae(u, 1, h0 + 3 + MAE_WINDOW, &mae) == 0, "both 1 h errors outside the window");

    /* a forecast whose hour passed while the daemon was down is dropped, not scored */
    int errs = u->err_n;
    check(fc_remember(u, h0 + 5, 1, 50) == 1, "forecast for h0+5 remembered");
    fc_add_sample(u, h0 + 7, 70);
    check(u->f_n == 0 && u->err_n == errs, "missed hour: forecast dropped without an error");

    /* state files of earlier versions (hourly means only) still load; unknown paths and bad lines are skipped */
    FILE *f = tmpfile();
    if (!f)
        return 2;
    fprintf(f, "grid/sa1-demand\t%ld\t1300\n", h0);
    fprintf(f, "grid/sa1-demand\t%ld\t1310.5\n", h0 + 1);
    fprintf(f, "no/such-point\t%ld\t1\n", h0);
    fprintf(f, "F\tno/such-point\t%ld\t1\t5\n", h0 + 2);
    fprintf(f, "E\tgrid/sa1-demand\tnot-a-number\n");
    fprintf(f, "garbage\n");
    rewind(f);
    struct target *tg3 = fresh(2);
    lines = fc_load(f, tg3, 2);
    fclose(f);
    check(lines == 2, "old format: the two hourly means are read, the rest skipped");
    check(tg3[0].h_n == 2 && tg3[0].f_n == 0 && tg3[0].err_n == 0, "old format: history only");
    check_near(tg3[0].h_val[1], 1310.5, "old format: value read");

    /* the error ring wraps without losing the newest errors */
    struct target *tg4 = fresh(1);
    for (int k = 0; k < MAX_ERRORS + 10; k++) {
        fc_remember(&tg4[0], h0 + k, 1, 0);
        fc_add_sample(&tg4[0], h0 + k, k);
    }
    check(tg4[0].err_n == MAX_ERRORS, "error ring is full, not overrun");
    struct target *tg5 = restart(tg4, 1, &lines);
    long last = h0 + MAX_ERRORS + 9;
    check(fc_mae(&tg5[0], 1, last + 1, &mae) == MAE_WINDOW, "after the restart the window holds MAE_WINDOW errors");
    check_near(mae, (double)(last - h0) - (MAE_WINDOW - 1) / 2.0, "after the restart: mean of the newest errors");

    free(tg);
    free(tg2);
    free(tg3);
    free(tg4);
    free(tg5);
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
