/* Host test of plantenable.h (Guideline 36 hot-water plant enable): make -C gateway test-plantenable
 * SPDX-License-Identifier: Apache-2.0 */
#include <math.h>
#include <stdio.h>

#include "plantenable.h"

static int checks, failed;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failed++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static struct plant_enable g36(void)
{
    /* HW-LOT 75 F = 23.9 C, disable above it + 1 F, I = 0, 15 min on/off, 3 min without requests */
    struct plant_enable p = {.lockout = 23.9, .deadband = 0.56, .ignore = 0, .min_on_s = 900, .min_off_s = 900,
                             .no_request_s = 180};
    return p;
}

/* run from t0 to t1 in 5 s steps with fixed inputs; returns the last state */
static int run(struct plant_enable *p, double t0, double t1, double req, double oat, enum pe_reason *why)
{
    int on = p->on;
    for (double t = t0; t < t1; t += 5)
        on = pe_update(p, req, oat, 1, t, why);
    return on;
}

int main(void)
{
    enum pe_reason why;
    struct plant_enable p = g36();
    pe_init(&p, 0, 0);
    /* a request on a cool day starts it at once (no history: minimum off already served) */
    CHECK(pe_update(&p, 1, 15, 1, 0, &why) == 1 && why == PE_ON, "request at 15 C: on");
    /* requests stop: stays on for the 15 min minimum, then off after 3 min without requests */
    CHECK(run(&p, 5, 600, 0, 15, &why) == 1 && why == PE_MIN_ON, "within minimum on time: still on");
    run(&p, 600, 905, 0, 15, &why);
    CHECK(p.on == 0 && why == PE_NO_REQUESTS, "off after 15 min on and 3 min quiet, reason %d", why);
    /* a new request within 15 min of stopping waits for the minimum off time */
    CHECK(run(&p, 905, 1500, 1, 15, &why) == 0 && why == PE_MIN_OFF, "minimum off time holds it off");
    CHECK(run(&p, 1500, 1810, 1, 15, &why) == 1, "on again after 15 min off");
    /* lockout: no start at or above HW-LOT, even with requests */
    struct plant_enable q = g36();
    pe_init(&q, 0, 0);
    CHECK(pe_update(&q, 3, 27.2, 1, 0, &why) == 0 && why == PE_LOCKED_OUT, "27.2 C: locked out despite requests");
    CHECK(pe_update(&q, 1, 23.9, 1, 5, &why) == 0 && why == PE_LOCKED_OUT, "at HW-LOT exactly: still locked out");
    CHECK(pe_update(&q, 1, 23.8, 1, 10, &why) == 1, "just below HW-LOT: on");
    /* once on, it runs through the deadband and stops above HW-LOT + 1 F (after its minimum on time) */
    CHECK(run(&q, 15, 1000, 1, 24.3, &why) == 1 && why == PE_ON, "24.3 C (inside the 1 F band): stays on");
    CHECK(run(&q, 1000, 1010, 1, 24.5, &why) == 0 && why == PE_LOCKED_OUT, "24.5 C: off, locked out");
    /* a warming day mid-run: locked out but the minimum on time comes first */
    struct plant_enable r = g36();
    pe_init(&r, 0, 0);
    pe_update(&r, 1, 20, 1, 0, &why);
    CHECK(pe_update(&r, 1, 26, 1, 300, &why) == 1 && why == PE_MIN_ON, "hot after 5 min: minimum on time first");
    CHECK(pe_update(&r, 1, 26, 1, 900, &why) == 0 && why == PE_LOCKED_OUT, "off at 15 min");
    /* ignores: with I = 1, one request is not enough */
    struct plant_enable s = g36();
    s.ignore = 1;
    pe_init(&s, 0, 0);
    CHECK(pe_update(&s, 1, 10, 1, 0, &why) == 0 && why == PE_NO_REQUESTS, "I=1: one request ignored");
    CHECK(pe_update(&s, 2, 10, 1, 5, &why) == 1, "I=1: two requests start it");
    /* schedule off stops it (after the minimum on time) and keeps it off */
    CHECK(pe_update(&s, 2, 10, 0, 905, &why) == 0 && why == PE_SCHEDULE, "schedule off: off");
    CHECK(pe_update(&s, 2, 10, 0, 3000, &why) == 0 && why == PE_SCHEDULE, "schedule off: stays off");
    /* outdoor temperature unknown: the requests decide */
    struct plant_enable u = g36();
    pe_init(&u, 0, 0);
    CHECK(pe_update(&u, 1, NAN, 1, 0, &why) == 1, "OAT unknown, request: on");
    /* a running plant at restart keeps running */
    struct plant_enable v = g36();
    pe_init(&v, 1, 0);
    CHECK(pe_update(&v, 1, 15, 1, 0, &why) == 1 && why == PE_ON, "restart while running: stays on");
    /* the 3 min without requests restarts when a request comes back */
    struct plant_enable w = g36();
    pe_init(&w, 1, 0);
    run(&w, 0, 170, 0, 15, &why);
    pe_update(&w, 1, 15, 1, 170, &why);
    CHECK(run(&w, 175, 340, 0, 15, &why) == 1, "quiet timer restarted by a request");
    CHECK(run(&w, 340, 360, 0, 15, &why) == 0, "then off after 3 quiet minutes");

    /* pump and proof of flow (ps_update): the heat pump only with proven flow, the pump runs on after it */
    int pump, hp;
    struct plant_seq q2 = {.overrun_s = 180};
    ps_init(&q2, 0);
    ps_update(&q2, 0, 0, 0, 0, &pump, &hp);
    CHECK(!pump && !hp, "plant off: pump and heat pump off");
    ps_update(&q2, 1, 0, 0, 5, &pump, &hp);
    CHECK(pump && !hp, "plant on, no proof yet: pump on, heat pump waits");
    ps_update(&q2, 1, 1, 0, 10, &pump, &hp);
    CHECK(pump && hp, "flow proven: heat pump enabled");
    ps_update(&q2, 1, 0, 1, 15, &pump, &hp);
    CHECK(pump && !hp, "proof lost: heat pump disabled at once, pump stays on");
    ps_update(&q2, 1, 1, 0, 20, &pump, &hp);
    CHECK(pump && hp, "proof back: heat pump enabled again");
    ps_update(&q2, 0, 1, 1, 100, &pump, &hp);
    CHECK(pump && !hp, "plant off: heat pump off first, pump still on");
    ps_update(&q2, 0, 1, 0, 105, &pump, &hp);
    CHECK(pump, "heat pump stopped: pump runs on");
    ps_update(&q2, 0, 1, 0, 284, &pump, &hp);
    CHECK(pump, "run-on not yet over at 179 s");
    ps_update(&q2, 0, 1, 0, 285, &pump, &hp);
    CHECK(!pump && !hp, "pump off 180 s after the heat pump stopped");
    /* an operator holds the heat pump on with the plant off: the pump runs with it, then runs on */
    ps_update(&q2, 0, 0, 1, 400, &pump, &hp);
    CHECK(pump && !hp, "heat pump held on by an operator: pump on, our heat pump slot off");
    ps_update(&q2, 0, 1, 0, 500, &pump, &hp);
    CHECK(pump, "operator released it: pump runs on");
    ps_update(&q2, 0, 1, 0, 680, &pump, &hp);
    CHECK(!pump, "and stops 180 s later");
    /* restart while the plant is off and the heat pump not running: no run-on to serve */
    struct plant_seq r2 = {.overrun_s = 180};
    ps_init(&r2, 0);
    ps_update(&r2, 0, 1, 0, 0, &pump, &hp);
    CHECK(!pump && !hp, "restart with everything off: pump stays off");
    printf("%d checks, %d failed\n", checks, failed);
    return failed != 0;
}
