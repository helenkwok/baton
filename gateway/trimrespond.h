/*
 * Trim and respond (ASHRAE Guideline 36, section 5.1.14): a setpoint reset driven by requests from the loads.
 * Every step (T) the setpoint is trimmed by a small amount (SPtrim); when more than I requests are present it also
 * responds by SPres for each request above I, the response at most SPres-max, so the net step is SPtrim plus the
 * response (as in LBNL's Modelica Buildings Library, Controls.OBC.ASHRAE.G36.Generic.TrimAndRespond). It never
 * leaves [SPmin, SPmax]. It starts at SP0 and holds there for Td after the plant is enabled. ctrld uses it for the hot-water supply temperature with
 * the outdoor-air reset line as SPmax: the loads, not the weather alone, decide how hot the water must be.
 *
 * Header only, no QNX calls: host-tested by test_trimrespond.c.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef TRIMRESPOND_H
#define TRIMRESPOND_H

#include <math.h>

struct trim_respond {
    double trim, respond, respond_max;   /* SPtrim (negative to lower the setpoint), SPres, SPres-max (same sign) */
    double ignore;                       /* I: requests ignored */
    double step_s, delay_s;              /* T, Td */
    double sp;                           /* the current setpoint */
    double t_start, t_next;              /* seconds: when it started, when the next step is due */
    int started;
};

/* (re)start at sp0, at time now (seconds) */
static inline void tr_start(struct trim_respond *t, double sp0, double now)
{
    t->sp = sp0;
    t->t_start = now;
    t->t_next = now + t->delay_s;
    t->started = 1;
}

/* one call per control cycle: requests is the sum of the loads' requests; returns 1 when a step was taken.
   The setpoint stays within [sp_min, sp_max]; sp_max may move (e.g. with the outdoor temperature). */
static inline int tr_update(struct trim_respond *t, double requests, double sp_min, double sp_max, double now)
{
    int stepped = 0;
    if (t->started && now >= t->t_next) {
        double r = isfinite(requests) ? floor(requests + 0.5) : 0.0;
        double d = 0.0;                     /* the response, added to the trim */
        if (r > t->ignore) {
            d = t->respond * (r - t->ignore);
            if (fabs(d) > fabs(t->respond_max))
                d = t->respond_max;
        }
        t->sp += t->trim + d;
        t->t_next += t->step_s;
        if (t->t_next < now)                /* resumed after a long pause: no burst of steps */
            t->t_next = now + t->step_s;
        stepped = 1;
    }
    if (sp_max < sp_min)
        sp_max = sp_min;
    t->sp = fmin(sp_max, fmax(sp_min, t->sp));
    return stepped;
}

#endif
