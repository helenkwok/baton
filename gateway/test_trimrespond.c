/* Host test of trimrespond.h (Guideline 36 trim and respond): make -C gateway test-trimrespond
 * SPDX-License-Identifier: Apache-2.0 */
#include <math.h>
#include <stdio.h>

#include "trimrespond.h"

static int checks, failed;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failed++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static struct trim_respond hw(void)
{
    /* hot-water supply: trim 0.5 K down every 2 min, respond 1 K up per request above none, at most 2 K a step */
    struct trim_respond t = {.trim = -0.5, .respond = 1.0, .respond_max = 2.0, .ignore = 0, .step_s = 120,
                             .delay_s = 600};
    return t;
}

int main(void)
{
    struct trim_respond t = hw();
    tr_start(&t, 45.0, 0);
    /* holds SP0 for Td */
    for (double s = 0; s < 600; s += 5)
        tr_update(&t, 0, 30, 50, s);
    CHECK(t.sp == 45.0, "held at SP0 during Td, got %g", t.sp);
    /* then trims 0.5 K per 2 min with no requests: 10 steps in 20 min */
    for (double s = 600; s < 600 + 20 * 60; s += 5)
        tr_update(&t, 0, 30, 50, s);
    CHECK(fabs(t.sp - 40.0) < 1e-9, "trimmed to 40, got %g", t.sp);
    /* never below SPmin */
    for (double s = 1800; s < 1800 + 3 * 3600; s += 5)
        tr_update(&t, 0, 30, 50, s);
    CHECK(t.sp == 30.0, "floored at SPmin 30, got %g", t.sp);
    /* trims and responds: 1 request = -0.5 + 1 = +0.5 K a step; 3 requests = -0.5 + 2 (capped) = +1.5 K */
    double now = 1800 + 3 * 3600;
    struct trim_respond u = t;
    for (int i = 0; i < 24; i++, now += 5)
        tr_update(&u, 1, 30, 50, now);                     /* 120 s = one step */
    CHECK(fabs(u.sp - 30.5) < 1e-9, "one request, one step: 30.5, got %g", u.sp);
    for (int i = 0; i < 24; i++, now += 5)
        tr_update(&u, 3, 30, 50, now);
    CHECK(fabs(u.sp - 32.0) < 1e-9, "three requests, response capped at +2: 32, got %g", u.sp);
    /* the ceiling moves (outdoor-air line): the setpoint follows it down at once */
    tr_update(&u, 3, 30, 31.5, now);
    CHECK(u.sp == 31.5, "clamped to the moving SPmax 31.5, got %g", u.sp);
    /* ignored requests: with I = 2, two requests still trim */
    struct trim_respond v = hw();
    v.ignore = 2;
    tr_start(&v, 40, 0);
    tr_update(&v, 2, 30, 50, 600);
    CHECK(fabs(v.sp - 39.5) < 1e-9, "two requests ignored: trim to 39.5, got %g", v.sp);
    tr_update(&v, 4, 30, 50, 720);
    CHECK(fabs(v.sp - 41.0) < 1e-9, "four requests, I=2: -0.5 + 2 to 41, got %g", v.sp);
    /* a long pause does not cause a burst of steps */
    tr_update(&v, 0, 30, 50, 720 + 3600);
    CHECK(fabs(v.sp - 40.5) < 1e-9, "one step after a pause: 40.5, got %g", v.sp);
    CHECK(v.t_next == 720 + 3600 + 120, "next step one T later, got %g", v.t_next);
    /* not started: nothing moves */
    struct trim_respond w = hw();
    w.sp = 44;
    CHECK(tr_update(&w, 5, 30, 50, 1e6) == 0 && w.sp == 44, "not started: no step");
    /* NaN requests count as none */
    struct trim_respond x = hw();
    tr_start(&x, 40, 0);
    tr_update(&x, NAN, 30, 50, 600);
    CHECK(fabs(x.sp - 39.5) < 1e-9, "NaN requests trim, got %g", x.sp);
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
